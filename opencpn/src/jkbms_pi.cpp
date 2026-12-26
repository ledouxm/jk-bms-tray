// jkbms_pi - JK BMS battery status overlay for OpenCPN.
//
// Reads the JSON API of jk-bms-monitor (https://github.com/TeckOfficial/jk-bms-monitor)
// and draws a small panel in a corner of the chart: state of charge, state,
// voltage and current. A click on the panel unfolds the details (power,
// capacity, time left, cells, temperatures, alarms). Works in OpenGL and
// classic mode, dims itself with the dusk/night colour schemes.
//
// License: GPL-2.0-or-later (it builds against the GPL OpenCPN plugin API, see opencpn/LICENSE)

#include <wx/wx.h>
#include <wx/fileconf.h>
#include <wx/graphics.h>
#include <wx/spinctrl.h>

#include <GL/gl.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ocpn_plugin.h"

#define PLUGIN_VERSION_MAJOR 1
#define PLUGIN_VERSION_MINOR 0

// ============================================================ mini JSON ====
// Just enough JSON to read /api/status: objects, arrays, numbers, strings, bools, null.
struct JVal {
  enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
  bool b = false;
  double n = 0;
  std::string s;
  std::vector<JVal> a;
  std::map<std::string, JVal> o;

  const JVal& operator[](const std::string& k) const {
    static const JVal none;
    if (type != OBJ) return none;
    auto it = o.find(k);
    return it == o.end() ? none : it->second;
  }
  bool has(const std::string& k) const { return type == OBJ && o.count(k) && o.at(k).type != NUL; }
  double num(double def = 0) const { return type == NUM ? n : (type == BOOL ? (b ? 1 : 0) : def); }
  bool truthy() const { return type == BOOL ? b : (type == NUM ? n != 0 : type != NUL); }
};

class JParser {
 public:
  explicit JParser(const std::string& t) : t_(t) {}
  bool parse(JVal& out) { ws(); return value(out); }

 private:
  const std::string& t_;
  size_t i_ = 0;
  void ws() { while (i_ < t_.size() && isspace((unsigned char)t_[i_])) i_++; }
  bool lit(const char* w) {
    size_t l = strlen(w);
    if (t_.compare(i_, l, w) != 0) return false;
    i_ += l;
    return true;
  }
  bool str(std::string& s) {
    if (t_[i_] != '"') return false;
    i_++;
    while (i_ < t_.size() && t_[i_] != '"') {
      char c = t_[i_++];
      if (c == '\\' && i_ < t_.size()) {
        char e = t_[i_++];
        switch (e) {
          case 'n': s += '\n'; break;
          case 't': s += '\t'; break;
          case 'u': {  // basic multilingual plane -> UTF-8
            if (i_ + 4 > t_.size()) return false;
            unsigned cp = std::stoul(t_.substr(i_, 4), nullptr, 16);
            i_ += 4;
            if (cp < 0x80) s += (char)cp;
            else if (cp < 0x800) { s += (char)(0xC0 | cp >> 6); s += (char)(0x80 | (cp & 0x3F)); }
            else { s += (char)(0xE0 | cp >> 12); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
            break;
          }
          default: s += e;
        }
      } else {
        s += c;
      }
    }
    if (i_ >= t_.size()) return false;
    i_++;
    return true;
  }
  bool value(JVal& v) {
    if (i_ >= t_.size()) return false;
    char c = t_[i_];
    if (c == '{') {
      v.type = JVal::OBJ;
      i_++; ws();
      if (t_[i_] == '}') { i_++; return true; }
      while (true) {
        std::string k;
        ws();
        if (!str(k)) return false;
        ws();
        if (t_[i_++] != ':') return false;
        ws();
        if (!value(v.o[k])) return false;
        ws();
        if (t_[i_] == ',') { i_++; continue; }
        if (t_[i_] == '}') { i_++; return true; }
        return false;
      }
    }
    if (c == '[') {
      v.type = JVal::ARR;
      i_++; ws();
      if (t_[i_] == ']') { i_++; return true; }
      while (true) {
        v.a.emplace_back();
        ws();
        if (!value(v.a.back())) return false;
        ws();
        if (t_[i_] == ',') { i_++; continue; }
        if (t_[i_] == ']') { i_++; return true; }
        return false;
      }
    }
    if (c == '"') { v.type = JVal::STR; return str(v.s); }
    if (lit("true")) { v.type = JVal::BOOL; v.b = true; return true; }
    if (lit("false")) { v.type = JVal::BOOL; v.b = false; return true; }
    if (lit("null")) { v.type = JVal::NUL; return true; }
    char* end = nullptr;
    v.n = strtod(t_.c_str() + i_, &end);
    if (end == t_.c_str() + i_) return false;
    v.type = JVal::NUM;
    i_ = end - t_.c_str();
    return true;
  }
};

// ============================================================ HTTP GET ====
// Plain HTTP/1.1 GET with "Connection: close" and short timeouts; the monitor runs on the LAN.
static bool HttpGet(const std::string& url, const std::string& path, std::string& body) {
  std::string u = url;
  if (u.rfind("http://", 0) == 0) u = u.substr(7);
  while (!u.empty() && u.back() == '/') u.pop_back();
  std::string host = u, port = "80";
  size_t colon = u.rfind(':');
  if (colon != std::string::npos) { host = u.substr(0, colon); port = u.substr(colon + 1); }

  addrinfo hints{}, *res = nullptr;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) return false;
  // try every address: "localhost" usually gives ::1 first while the monitor listens on IPv4 only
  int fd = -1;
  for (addrinfo* ai = res; ai; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    timeval tv{3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  if (fd < 0) return false;
  std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
  bool ok = send(fd, req.data(), req.size(), 0) == (ssize_t)req.size();
  std::string resp;
  if (ok) {
    char buf[4096];
    ssize_t n;
    while ((n = recv(fd, buf, sizeof buf, 0)) > 0) resp.append(buf, n);
  }
  close(fd);
  size_t sep = resp.find("\r\n\r\n");
  if (!ok || sep == std::string::npos || resp.compare(0, 12, "HTTP/1.1 200") != 0) return false;
  body = resp.substr(sep + 4);
  return true;
}

// ========================================================= data snapshot ===
struct Snapshot {
  bool reachable = false;   // monitor answered
  bool connected = false;   // monitor has a live BMS link
  JVal status;
  std::chrono::steady_clock::time_point when;
};

enum class BState { Offline, Charging, Discharging, Idle, Low };

static BState StateOf(const Snapshot& s, int low_soc) {
  if (!s.reachable || !s.connected || !s.status.has("summary")) return BState::Offline;
  const JVal& m = s.status["summary"];
  double cur = m["current"].num();
  if (cur > 0.05) return BState::Charging;
  if (m["soc"].num() <= low_soc) return BState::Low;
  if (cur < -0.05) return BState::Discharging;
  return BState::Idle;
}

static wxString StateLabel(BState st) {
  switch (st) {
    case BState::Charging: return wxString::FromUTF8("En charge");
    case BState::Discharging: return wxString::FromUTF8("En décharge");
    case BState::Idle: return wxString::FromUTF8("Au repos");
    case BState::Low: return wxString::FromUTF8("Batterie faible");
    default: return wxString::FromUTF8("BMS non connecté");
  }
}

static wxColour StateColour(BState st) {
  switch (st) {
    case BState::Charging: return wxColour(70, 160, 255);
    case BState::Discharging: return wxColour(255, 170, 40);
    case BState::Idle: return wxColour(80, 210, 110);
    case BState::Low: return wxColour(255, 70, 70);
    default: return wxColour(150, 150, 150);
  }
}

static wxString FmtDuration(double hours) {
  if (!(hours > 0) || hours > 999) return wxString::FromUTF8("–");
  int h = (int)hours;
  int m = (int)std::lround((hours - h) * 60);
  if (m == 60) { h++; m = 0; }
  return h ? wxString::Format("%d h %02d", h, m) : wxString::Format("%d min", m);
}

// ================================================================ plugin ===
class jkbms_pi;

class PrefsDialog : public wxDialog {
 public:
  PrefsDialog(wxWindow* parent, const wxString& url, int corner, int size_pct, int low_soc)
      : wxDialog(parent, wxID_ANY, wxString::FromUTF8("JK BMS – préférences")) {
    auto* grid = new wxFlexGridSizer(2, 8, 12);
    grid->AddGrowableCol(1);
    grid->Add(new wxStaticText(this, wxID_ANY, wxString::FromUTF8("Adresse du monitor")), 0, wxALIGN_CENTER_VERTICAL);
    m_url = new wxTextCtrl(this, wxID_ANY, url, wxDefaultPosition, wxSize(260, -1));
    grid->Add(m_url, 1, wxEXPAND);
    grid->Add(new wxStaticText(this, wxID_ANY, wxString::FromUTF8("Position")), 0, wxALIGN_CENTER_VERTICAL);
    wxArrayString corners;
    corners.Add(wxString::FromUTF8("En haut à gauche"));
    corners.Add(wxString::FromUTF8("En haut à droite"));
    corners.Add(wxString::FromUTF8("En bas à gauche"));
    corners.Add(wxString::FromUTF8("En bas à droite"));
    m_corner = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, corners);
    m_corner->SetSelection(corner);
    grid->Add(m_corner, 1, wxEXPAND);
    grid->Add(new wxStaticText(this, wxID_ANY, wxString::FromUTF8("Taille (%)")), 0, wxALIGN_CENTER_VERTICAL);
    m_size = new wxSpinCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 50, 300, size_pct);
    grid->Add(m_size, 1, wxEXPAND);
    grid->Add(new wxStaticText(this, wxID_ANY, wxString::FromUTF8("Batterie faible sous (%)")), 0, wxALIGN_CENTER_VERTICAL);
    m_low = new wxSpinCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 0, 100, low_soc);
    grid->Add(m_low, 1, wxEXPAND);

    auto* top = new wxBoxSizer(wxVERTICAL);
    top->Add(grid, 1, wxEXPAND | wxALL, 14);
    top->Add(CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);
    SetSizerAndFit(top);
    Centre();
  }
  wxString Url() const { return m_url->GetValue().Trim().Trim(false); }
  int Corner() const { return m_corner->GetSelection(); }
  int SizePct() const { return m_size->GetValue(); }
  int LowSoc() const { return m_low->GetValue(); }

 private:
  wxTextCtrl* m_url;
  wxChoice* m_corner;
  wxSpinCtrl* m_size;
  wxSpinCtrl* m_low;
};

// Timer living on the GUI thread: picks up new data from the worker and asks for a redraw.
class RefreshTimer : public wxTimer {
 public:
  explicit RefreshTimer(jkbms_pi* p) : m_plugin(p) {}
  void Notify() override;

 private:
  jkbms_pi* m_plugin;
};

class jkbms_pi : public opencpn_plugin_118 {
 public:
  explicit jkbms_pi(void* ppimgr) : opencpn_plugin_118(ppimgr) {}

  // ---- identity
  int GetAPIVersionMajor() override { return API_VERSION_MAJOR; }
  int GetAPIVersionMinor() override { return API_VERSION_MINOR; }
  int GetPlugInVersionMajor() override { return PLUGIN_VERSION_MAJOR; }
  int GetPlugInVersionMinor() override { return PLUGIN_VERSION_MINOR; }
  wxString GetCommonName() override { return "JK BMS"; }
  wxString GetShortDescription() override { return wxString::FromUTF8("État de la batterie (JK BMS) sur la carte"); }
  wxString GetLongDescription() override {
    return wxString::FromUTF8(
        "Affiche l'état de charge d'une batterie gérée par un JK BMS dans un coin de la carte, "
        "à partir de l'API de jk-bms-monitor. Cliquer sur l'encart affiche le détail : tension, "
        "courant, puissance, autonomie, cellules, températures, alarmes.");
  }
  wxBitmap* GetPlugInBitmap() override { return &m_plugin_icon; }

  // ---- lifecycle
  int Init() override {
    LoadConfig();
    m_plugin_icon = MakeIcon(32, BState::Idle, 60, 1.0);
    m_icon = MakeIcon(32, BState::Offline, -1, m_dim);
    m_tool = InsertPlugInTool("JK BMS", &m_icon, &m_icon, wxITEM_CHECK, wxString::FromUTF8("Batterie (JK BMS)"),
                              "", nullptr, -1, 0, this);
    SetToolbarItemState(m_tool, m_visible);

    m_stop = false;
    m_worker = std::thread([this] { WorkerLoop(); });
    m_timer = std::make_unique<RefreshTimer>(this);
    m_timer->Start(1000);

    return WANTS_OVERLAY_CALLBACK | WANTS_OPENGL_OVERLAY_CALLBACK | WANTS_TOOLBAR_CALLBACK |
           INSTALLS_TOOLBAR_TOOL | WANTS_CONFIG | WANTS_PREFERENCES | WANTS_MOUSE_EVENTS;
  }

  bool DeInit() override {
    if (m_timer) m_timer->Stop();
    m_timer.reset();
    {
      std::lock_guard<std::mutex> lk(m_mx);
      m_stop = true;
    }
    m_cv.notify_all();
    if (m_worker.joinable()) m_worker.join();
    SaveConfig();
    RemovePlugInTool(m_tool);
    return true;
  }

  // ---- toolbar / prefs / colours
  int GetToolbarToolCount() override { return 1; }

  void OnToolbarToolCallback(int) override {
    m_visible = !m_visible;
    SetToolbarItemState(m_tool, m_visible);
    SaveConfig();
    Redraw();
  }

  void ShowPreferencesDialog(wxWindow* parent) override {
    PrefsDialog dlg(parent, m_url, m_corner, m_size_pct, m_low_soc);
    if (dlg.ShowModal() != wxID_OK) return;
    {
      std::lock_guard<std::mutex> lk(m_mx);
      m_url = dlg.Url();
    }
    m_corner = dlg.Corner();
    m_size_pct = dlg.SizePct();
    m_low_soc = dlg.LowSoc();
    SaveConfig();
    m_cv.notify_all();  // fetch now from the new address
    m_dirty = true;
    Redraw();
  }

  void SetColorScheme(PI_ColorScheme cs) override {
    m_dim = cs == PI_GLOBAL_COLOR_SCHEME_DUSK ? 0.55 : cs == PI_GLOBAL_COLOR_SCHEME_NIGHT ? 0.3 : 1.0;
    m_dirty = true;
    UpdateToolIcon();
    Redraw();
  }

  // ---- drawing
  bool RenderOverlayMultiCanvas(wxDC& dc, PlugIn_ViewPort* vp, int canvas, int priority) override {
    if (!Wanted(canvas, priority)) return false;
    Prepare(vp);
    dc.DrawBitmap(wxBitmap(m_img), m_box.x, m_box.y, true);
    return true;
  }

  bool RenderGLOverlayMultiCanvas(wxGLContext*, PlugIn_ViewPort* vp, int canvas, int priority) override {
    if (!Wanted(canvas, priority)) return false;
    bool changed = Prepare(vp);
    if (!m_tex || changed || m_tex_dirty) UploadTexture();

    glPushAttrib(GL_ENABLE_BIT | GL_TEXTURE_BIT | GL_COLOR_BUFFER_BIT | GL_CURRENT_BIT);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, m_tex);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColor4f(1, 1, 1, 1);
    float x0 = m_box.x, y0 = m_box.y, x1 = x0 + m_box.width, y1 = y0 + m_box.height;
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex2f(x0, y0);
    glTexCoord2f(1, 0); glVertex2f(x1, y0);
    glTexCoord2f(1, 1); glVertex2f(x1, y1);
    glTexCoord2f(0, 1); glVertex2f(x0, y1);
    glEnd();
    glBindTexture(GL_TEXTURE_2D, 0);
    glPopAttrib();
    return true;
  }

  // ---- mouse: click on the panel unfolds / folds the details
  bool MouseEventHook(wxMouseEvent& ev) override {
    if (!m_visible || m_box.IsEmpty() || GetCanvasIndexUnderMouse() != 0) return false;
    if (!m_box.Contains(ev.GetPosition())) return false;
    if (ev.LeftDown() || ev.LeftDClick() || ev.Dragging()) return true;  // keep the chart from panning
    if (ev.LeftUp()) {
      m_expanded = !m_expanded;
      m_dirty = true;
      SaveConfig();
      Redraw();
      return true;
    }
    return false;
  }

  // ---- called by RefreshTimer on the GUI thread
  void Tick() {
    bool fresh = m_fresh.exchange(false);
    // the "updated n s ago" line and the stale check need a periodic repaint even without new data
    if (fresh || (m_expanded && ++m_ticks % 5 == 0)) {
      m_dirty = true;
      Redraw();
    }
    if (fresh) UpdateToolIcon();
  }

 private:
  // settings
  wxString m_url = "http://localhost:8000";
  int m_corner = 1;  // 0 TL, 1 TR, 2 BL, 3 BR
  int m_size_pct = 100;
  int m_low_soc = 20;
  bool m_visible = true;
  bool m_expanded = false;

  // runtime
  int m_tool = -1;
  wxBitmap m_icon;          // toolbar button, follows the battery
  wxBitmap m_plugin_icon;   // fixed picture for the plugin manager
  std::string m_icon_key;   // what m_icon currently shows
  double m_dim = 1.0;
  std::thread m_worker;
  std::mutex m_mx;
  std::condition_variable m_cv;
  bool m_stop = false;
  Snapshot m_snap;               // guarded by m_mx
  std::atomic<bool> m_fresh{false};
  std::unique_ptr<RefreshTimer> m_timer;
  int m_ticks = 0;

  wxImage m_img;
  wxRect m_box;
  bool m_dirty = true;
  bool m_tex_dirty = true;
  GLuint m_tex = 0;

  void Redraw() {
    if (wxWindow* w = GetOCPNCanvasWindow()) RequestRefresh(w);
  }

  bool Wanted(int canvas, int priority) const {
    return m_visible && canvas == 0 && priority == OVERLAY_OVER_UI;
  }

  // ---------------------------------------------------------- worker ---
  void WorkerLoop() {
    std::unique_lock<std::mutex> lk(m_mx);
    while (!m_stop) {
      std::string url = std::string(m_url.ToUTF8());
      lk.unlock();
      Snapshot s;
      std::string body;
      if (HttpGet(url, "/api/status", body)) {
        JParser p(body);
        if (p.parse(s.status)) {
          s.reachable = true;
          s.connected = s.status["connected"].truthy();
        }
      }
      s.when = std::chrono::steady_clock::now();
      lk.lock();
      m_snap = std::move(s);
      m_fresh = true;
      m_cv.wait_for(lk, std::chrono::seconds(5), [this] { return m_stop; });
    }
  }

  // ---------------------------------------------------------- config ---
  void LoadConfig() {
    wxFileConfig* c = GetOCPNConfigObject();
    if (!c) return;
    c->SetPath("/PlugIns/JKBMS");
    c->Read("Url", &m_url, m_url);
    c->Read("Corner", &m_corner, m_corner);
    c->Read("SizePercent", &m_size_pct, m_size_pct);
    c->Read("LowSoc", &m_low_soc, m_low_soc);
    c->Read("Visible", &m_visible, m_visible);
    c->Read("Expanded", &m_expanded, m_expanded);
  }

  void SaveConfig() {
    wxFileConfig* c = GetOCPNConfigObject();
    if (!c) return;
    c->SetPath("/PlugIns/JKBMS");
    c->Write("Url", m_url);
    c->Write("Corner", m_corner);
    c->Write("SizePercent", m_size_pct);
    c->Write("LowSoc", m_low_soc);
    c->Write("Visible", m_visible);
    c->Write("Expanded", m_expanded);
  }

  // ---------------------------------------------------------- render ---
  wxColour Dim(const wxColour& c, int alpha = 255) const {
    return wxColour(c.Red() * m_dim, c.Green() * m_dim, c.Blue() * m_dim, alpha);
  }

  double Scale() const {
    double s = m_size_pct / 100.0;
    s *= OCPN_GetDisplayContentScaleFactor();
    return std::max(0.3, s);
  }

  // Rebuilds the panel image when needed and places it; returns true when the image changed.
  bool Prepare(PlugIn_ViewPort* vp) {
    bool changed = false;
    if (m_dirty || m_img.IsOk() == false) {
      Snapshot snap;
      {
        std::lock_guard<std::mutex> lk(m_mx);
        snap = m_snap;
      }
      m_img = RenderPanel(snap);
      m_dirty = false;
      m_tex_dirty = true;
      changed = true;
    }
    int W = vp ? vp->pix_width : 800, H = vp ? vp->pix_height : 600;
    double s = Scale();
    // stay clear of the compass (top right), the toolbar (top left) and the chart bar (bottom)
    int mx = std::lround(12 * s), top = std::lround(70 * s), bottom = std::lround(50 * s);
    int w = m_img.GetWidth(), h = m_img.GetHeight();
    int x = (m_corner % 2 == 0) ? (m_corner == 0 ? std::lround(60 * s) : mx) : W - w - mx;
    int y = (m_corner < 2) ? top : H - h - bottom;
    m_box = wxRect(std::max(0, x), std::max(0, y), w, h);
    return changed;
  }

  wxImage RenderPanel(const Snapshot& snap) {
    const double s = Scale();
    const BState st = StateOf(snap, m_low_soc);
    const JVal& m = snap.status["summary"];
    const bool online = st != BState::Offline;
    const wxColour accent = StateColour(st);

    // text content
    wxString big = online ? wxString::Format("%d %%", (int)std::lround(m["soc"].num())) : wxString("--");
    wxString line1 = StateLabel(st);
    wxString line2;
    if (online)
      line2 = wxString::Format("%.2f V   %+.1f A", m["total_voltage"].num(), m["current"].num());
    else
      line2 = snap.reachable ? wxString::FromUTF8("Monitor OK, BMS absent") : wxString::FromUTF8("Monitor injoignable");

    std::vector<std::pair<wxString, wxString>> rows;
    std::vector<double> cells;
    if (m_expanded && online) {
      double cur = m["current"].num(), remain = m["remain_ah"].num(), nominal = m["nominal_ah"].num();
      rows.push_back({wxString::FromUTF8("Puissance"), wxString::Format("%+.0f W", m["power"].num())});
      rows.push_back({wxString::FromUTF8("Capacité"), wxString::Format("%.1f / %.0f Ah", remain, nominal)});
      if (cur < -0.05) rows.push_back({wxString::FromUTF8("Autonomie"), FmtDuration(remain / -cur)});
      else if (cur > 0.05 && nominal > 0) rows.push_back({wxString::FromUTF8("Plein dans"), FmtDuration((nominal - remain) / cur)});
      for (const JVal& c : snap.status["cells"].a) cells.push_back(c.num());
      if (!cells.empty()) {
        auto mm = std::minmax_element(cells.begin(), cells.end());
        rows.push_back({wxString::FromUTF8("Cellules"),
                        wxString::Format(wxString::FromUTF8("%.3f – %.3f V"), *mm.first, *mm.second)});
        rows.push_back({wxString::FromUTF8("Écart"), wxString::Format("%.0f mV", m["delta_mv"].num())});
      }
      wxString temps;
      if (m.has("temp1")) temps += wxString::Format("%.1f", m["temp1"].num());
      if (m.has("temp2")) temps += wxString::Format(" / %.1f", m["temp2"].num());
      rows.push_back({wxString::FromUTF8("Températures"), temps + wxString::FromUTF8(" °C")});
      rows.push_back({wxString::FromUTF8("MOS"), wxString::Format(wxString::FromUTF8("%.1f °C"), m["mos_temp"].num())});
      if (m["balance_action"].truthy())
        rows.push_back({wxString::FromUTF8("Équilibrage"), wxString::Format("%.2f A", m["balance_current"].num())});
      if (!m["mos_charge"].truthy()) rows.push_back({wxString::FromUTF8("Charge"), wxString::FromUTF8("coupée")});
      if (!m["mos_discharge"].truthy()) rows.push_back({wxString::FromUTF8("Décharge"), wxString::FromUTF8("coupée")});
      rows.push_back({wxString::FromUTF8("Cycles / SOH"), wxString::Format("%.0f / %.0f %%", m["cycles"].num(), m["soh"].num())});
      if (m["alarm"].truthy())
        rows.push_back({wxString::FromUTF8("⚠ Alarme"), wxString::FromUTF8(m["alarms_hex"].s.c_str())});
      long age = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - snap.when).count();
      rows.push_back({wxString::FromUTF8("Lecture"), wxString::Format("il y a %ld s", age)});
    }

    // fonts
    wxFont fBig(wxFontInfo(std::lround(24 * s)).Bold().FaceName("Sans"));
    wxFont fMid(wxFontInfo(std::lround(10.5 * s)).Bold().FaceName("Sans"));
    wxFont fSmall(wxFontInfo(std::lround(9.5 * s)).FaceName("Sans"));

    // measure with a scratch context
    wxImage probe(4, 4);
    probe.InitAlpha();
    std::unique_ptr<wxGraphicsContext> pg(wxGraphicsContext::Create(probe));
    auto textW = [&](const wxFont& f, const wxString& t, double* h = nullptr) {
      double w, hh, d, e;
      pg->SetFont(f, *wxWHITE);
      pg->GetTextExtent(t, &w, &hh, &d, &e);
      if (h) *h = hh;
      return w;
    };
    const double pad = 10 * s, gap = 10 * s;
    const double gaugeW = 22 * s, gaugeH = 44 * s;
    double hBig, hMid, hSmall;
    double wBig = textW(fBig, big, &hBig);
    double wl1 = textW(fMid, line1, &hMid);
    double wl2 = textW(fSmall, line2, &hSmall);
    double headW = gaugeW + gap + std::max(wBig, std::max(wl1, wl2));
    double headH = std::max(gaugeH, hBig + hMid + hSmall);
    double labW = 0, valW = 0;
    for (auto& r : rows) {
      labW = std::max(labW, textW(fSmall, r.first));
      valW = std::max(valW, textW(fSmall, r.second));
    }
    double rowH = hSmall * 1.15;
    double cellsH = cells.empty() ? 0 : 34 * s;
    double bodyH = rows.empty() ? 0 : (gap + rows.size() * rowH + (cellsH ? gap * 0.6 + cellsH : 0));
    double W = pad * 2 + std::max(headW, labW + gap * 1.5 + valW);
    double H = pad * 2 + headH + bodyH;
    pg.reset();

    int iw = (int)std::ceil(W), ih = (int)std::ceil(H);
    wxImage img(iw, ih);
    img.InitAlpha();
    memset(img.GetAlpha(), 0, (size_t)iw * ih);
    std::unique_ptr<wxGraphicsContext> g(wxGraphicsContext::Create(img));
    g->SetAntialiasMode(wxANTIALIAS_DEFAULT);

    // background with a thin accent border
    g->SetBrush(wxBrush(wxColour(18, 22, 28, 238)));
    g->SetPen(wxPen(Dim(accent, 230), std::max(1.0, 1.5 * s)));
    g->DrawRoundedRectangle(0.75 * s, 0.75 * s, W - 1.5 * s, H - 1.5 * s, 8 * s);

    // battery gauge
    double gx = pad, gy = pad + (headH - gaugeH) / 2;
    double tipH = 4 * s;
    g->SetPen(wxPen(Dim(wxColour(230, 230, 230)), std::max(1.0, 1.6 * s)));
    g->SetBrush(*wxTRANSPARENT_BRUSH);
    g->DrawRoundedRectangle(gx, gy + tipH, gaugeW, gaugeH - tipH, 2.5 * s);
    g->SetPen(*wxTRANSPARENT_PEN);
    g->SetBrush(wxBrush(Dim(wxColour(230, 230, 230))));
    g->DrawRectangle(gx + gaugeW * 0.3, gy, gaugeW * 0.4, tipH);
    if (online) {
      double soc = std::max(0.0, std::min(100.0, m["soc"].num()));
      double ih2 = gaugeH - tipH - 6 * s;
      double fh = std::max(1.5 * s, ih2 * soc / 100);
      g->SetBrush(wxBrush(Dim(accent)));
      g->DrawRectangle(gx + 3 * s, gy + gaugeH - 3 * s - fh, gaugeW - 6 * s, fh);
      if (st == BState::Charging) {  // bolt
        wxGraphicsPath p = g->CreatePath();
        double cx = gx + gaugeW / 2, cy = gy + tipH + (gaugeH - tipH) / 2, k = gaugeH / 44;
        p.MoveToPoint(cx + 3 * k * s, cy - 11 * k * s);
        p.AddLineToPoint(cx - 6 * k * s, cy + 2 * k * s);
        p.AddLineToPoint(cx - 0.5 * k * s, cy + 2 * k * s);
        p.AddLineToPoint(cx - 3 * k * s, cy + 11 * k * s);
        p.AddLineToPoint(cx + 6 * k * s, cy - 2 * k * s);
        p.AddLineToPoint(cx + 0.5 * k * s, cy - 2 * k * s);
        p.CloseSubpath();
        g->SetBrush(wxBrush(Dim(*wxWHITE)));
        g->FillPath(p);
      }
    }

    // headline texts
    double tx = gx + gaugeW + gap;
    double ty = pad + (headH - (hBig + hMid + hSmall)) / 2;
    g->SetFont(fBig, Dim(online ? (st == BState::Low ? accent : *wxWHITE) : wxColour(170, 170, 170)));
    g->DrawText(big, tx, ty);
    g->SetFont(fMid, Dim(accent));
    g->DrawText(line1, tx, ty + hBig);
    g->SetFont(fSmall, Dim(wxColour(200, 200, 200)));
    g->DrawText(line2, tx, ty + hBig + hMid);

    // details
    if (!rows.empty()) {
      double y = pad + headH + gap * 0.5;
      g->SetPen(wxPen(Dim(wxColour(255, 255, 255, 50)), 1));
      g->StrokeLine(pad, y, W - pad, y);
      y += gap * 0.5;
      for (auto& r : rows) {
        bool alarm = r.first.StartsWith(wxString::FromUTF8("⚠"));
        g->SetFont(fSmall, Dim(alarm ? wxColour(255, 90, 90) : wxColour(160, 170, 180)));
        g->DrawText(r.first, pad, y);
        g->SetFont(fSmall, Dim(alarm ? wxColour(255, 90, 90) : wxColour(235, 235, 235)));
        double vw = textW_g(g.get(), fSmall, r.second);
        g->DrawText(r.second, W - pad - vw, y);
        y += rowH;
      }
      if (!cells.empty()) {  // one bar per cell, scaled between min-10mV and max+10mV
        y += gap * 0.6;
        auto mm = std::minmax_element(cells.begin(), cells.end());
        double lo = *mm.first - 0.010, hi = *mm.second + 0.010;
        double n = cells.size(), cg = 3 * s;
        double bw = (W - 2 * pad - (n - 1) * cg) / n;
        for (size_t i = 0; i < cells.size(); i++) {
          double frac = (cells[i] - lo) / (hi - lo);
          double bh = std::max(2 * s, cellsH * frac);
          wxColour c = cells[i] == *mm.second ? wxColour(90, 180, 255)
                       : cells[i] == *mm.first ? wxColour(255, 170, 60) : wxColour(120, 200, 140);
          g->SetPen(*wxTRANSPARENT_PEN);
          g->SetBrush(wxBrush(Dim(c, 220)));
          g->DrawRectangle(pad + i * (bw + cg), y + cellsH - bh, bw, bh);
        }
      }
    }
    g.reset();  // flushes into img
    return img;
  }

  static double textW_g(wxGraphicsContext* g, const wxFont& f, const wxString& t) {
    double w, h, d, e;
    g->SetFont(f, *wxWHITE);
    g->GetTextExtent(t, &w, &h, &d, &e);
    return w;
  }

  void UploadTexture() {
    int w = m_img.GetWidth(), h = m_img.GetHeight();
    std::vector<unsigned char> rgba((size_t)w * h * 4);
    const unsigned char* rgb = m_img.GetData();
    const unsigned char* a = m_img.GetAlpha();
    for (int i = 0; i < w * h; i++) {
      rgba[i * 4 + 0] = rgb[i * 3 + 0];
      rgba[i * 4 + 1] = rgb[i * 3 + 1];
      rgba[i * 4 + 2] = rgb[i * 3 + 2];
      rgba[i * 4 + 3] = a ? a[i] : 255;
    }
    if (!m_tex) glGenTextures(1, &m_tex);
    glBindTexture(GL_TEXTURE_2D, m_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    m_tex_dirty = false;
  }

  // Redraws the toolbar button only when what it shows changes: state, SOC in
  // 10 % steps, or the colour scheme. Avoids flicker in the toolbar.
  void UpdateToolIcon() {
    if (m_tool < 0) return;
    Snapshot snap;
    {
      std::lock_guard<std::mutex> lk(m_mx);
      snap = m_snap;
    }
    BState st = StateOf(snap, m_low_soc);
    int soc = st == BState::Offline ? -1 : (int)std::lround(snap.status["summary"]["soc"].num());
    int step = soc < 0 ? -1 : std::min(100, (soc + 5) / 10 * 10);
    std::string key = std::to_string((int)st) + "/" + std::to_string(step) + "/" + std::to_string(m_dim);
    if (key == m_icon_key) return;
    m_icon_key = key;
    m_icon = MakeIcon(32, st, step, m_dim);
    SetToolbarToolBitmaps(m_tool, &m_icon, &m_icon);
  }

  // Vertical battery with the fill level and colour of the state. The outline is
  // light with a dark halo so it reads on both light and dark toolbars.
  static wxBitmap MakeIcon(int px, BState st, int soc, double dim) {
    auto D = [dim](const wxColour& c) {
      return wxColour(c.Red() * dim, c.Green() * dim, c.Blue() * dim, c.Alpha());
    };
    wxImage img(px, px);
    img.InitAlpha();
    memset(img.GetAlpha(), 0, (size_t)px * px);
    {
      std::unique_ptr<wxGraphicsContext> g(wxGraphicsContext::Create(img));
      double k = px / 32.0;
      double bx = 9 * k, by = 6 * k, bw = 14 * k, bh = 24 * k;
      // halo + outline + tip
      g->SetBrush(*wxTRANSPARENT_BRUSH);
      g->SetPen(wxPen(wxColour(0, 0, 0, 150), 4 * k));
      g->DrawRoundedRectangle(bx, by, bw, bh, 2.5 * k);
      g->SetPen(wxPen(D(wxColour(225, 225, 225)), 2 * k));
      g->DrawRoundedRectangle(bx, by, bw, bh, 2.5 * k);
      g->SetPen(*wxTRANSPARENT_PEN);
      g->SetBrush(wxBrush(wxColour(0, 0, 0, 150)));
      g->DrawRectangle(12 * k, 1.5 * k, 8 * k, 5 * k);
      g->SetBrush(wxBrush(D(wxColour(225, 225, 225))));
      g->DrawRectangle(13 * k, 2.5 * k, 6 * k, 3.5 * k);
      // fill
      double inner = bh - 5 * k;
      if (soc >= 0) {
        double fh = std::max(2 * k, inner * std::max(0, std::min(100, soc)) / 100.0);
        g->SetBrush(wxBrush(D(StateColour(st))));
        g->DrawRectangle(bx + 2.5 * k, by + bh - 2.5 * k - fh, bw - 5 * k, fh);
      } else {  // no data: grey question mark-like dash
        g->SetBrush(wxBrush(D(StateColour(BState::Offline))));
        g->DrawRectangle(bx + 4 * k, by + bh / 2 - 1.5 * k, bw - 8 * k, 3 * k);
      }
      if (st == BState::Charging) {  // bolt over the fill
        wxGraphicsPath p = g->CreatePath();
        double cx = bx + bw / 2, cy = by + bh / 2;
        p.MoveToPoint(cx + 2 * k, cy - 8 * k);
        p.AddLineToPoint(cx - 4.5 * k, cy + 1.5 * k);
        p.AddLineToPoint(cx - 0.5 * k, cy + 1.5 * k);
        p.AddLineToPoint(cx - 2 * k, cy + 8 * k);
        p.AddLineToPoint(cx + 4.5 * k, cy - 1.5 * k);
        p.AddLineToPoint(cx + 0.5 * k, cy - 1.5 * k);
        p.CloseSubpath();
        g->SetPen(wxPen(wxColour(0, 0, 0, 160), 1.2 * k));
        g->SetBrush(wxBrush(D(*wxWHITE)));
        g->DrawPath(p);
      }
    }
    return wxBitmap(img);
  }
};

void RefreshTimer::Notify() { m_plugin->Tick(); }

// ============================================================ factories ===
extern "C" DECL_EXP opencpn_plugin* create_pi(void* ppimgr) { return new jkbms_pi(ppimgr); }
extern "C" DECL_EXP void destroy_pi(opencpn_plugin* p) { delete p; }
