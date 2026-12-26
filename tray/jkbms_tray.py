#!/usr/bin/env python3
"""JK BMS tray icon for the Raspberry Pi desktop (wf-panel-pi, labwc, Wayland).

Reads the JSON API of jk-bms-monitor (https://github.com/TeckOfficial/jk-bms-monitor)
and shows the battery as a StatusNotifierItem in the panel tray:

  - icon: battery gauge + state of charge in percent, coloured by state
  - hover: tooltip with voltage, current, power, temperatures, cells, alarms ...
  - left click: open the web dashboard
  - right click: menu with the same details

Only uses what Raspberry Pi OS ships: python3-gi (Gio/GLib) and python3-cairo.
The SNI and dbusmenu protocols are implemented directly over D-Bus, because
AppIndicator cannot set a tooltip.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import threading
import time
import urllib.request

import cairo
from gi.repository import Gio, GLib

SNI_XML = """
<node>
  <interface name="org.kde.StatusNotifierItem">
    <property name="Category" type="s" access="read"/>
    <property name="Id" type="s" access="read"/>
    <property name="Title" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="WindowId" type="i" access="read"/>
    <property name="IconName" type="s" access="read"/>
    <property name="IconPixmap" type="a(iiay)" access="read"/>
    <property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
    <property name="ItemIsMenu" type="b" access="read"/>
    <property name="Menu" type="o" access="read"/>
    <method name="Activate"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
    <method name="SecondaryActivate"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
    <method name="ContextMenu"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
    <method name="Scroll"><arg name="delta" type="i" direction="in"/><arg name="orientation" type="s" direction="in"/></method>
    <signal name="NewTitle"/>
    <signal name="NewIcon"/>
    <signal name="NewToolTip"/>
    <signal name="NewStatus"><arg name="status" type="s"/></signal>
  </interface>
</node>
"""

MENU_XML = """
<node>
  <interface name="com.canonical.dbusmenu">
    <property name="Version" type="u" access="read"/>
    <property name="TextDirection" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconThemePath" type="as" access="read"/>
    <method name="GetLayout">
      <arg type="i" name="parentId" direction="in"/>
      <arg type="i" name="recursionDepth" direction="in"/>
      <arg type="as" name="propertyNames" direction="in"/>
      <arg type="u" name="revision" direction="out"/>
      <arg type="(ia{sv}av)" name="layout" direction="out"/>
    </method>
    <method name="GetGroupProperties">
      <arg type="ai" name="ids" direction="in"/>
      <arg type="as" name="propertyNames" direction="in"/>
      <arg type="a(ia{sv})" name="properties" direction="out"/>
    </method>
    <method name="GetProperty">
      <arg type="i" name="id" direction="in"/>
      <arg type="s" name="name" direction="in"/>
      <arg type="v" name="value" direction="out"/>
    </method>
    <method name="Event">
      <arg type="i" name="id" direction="in"/>
      <arg type="s" name="eventId" direction="in"/>
      <arg type="v" name="data" direction="in"/>
      <arg type="u" name="timestamp" direction="in"/>
    </method>
    <method name="EventGroup">
      <arg type="a(isvu)" name="events" direction="in"/>
      <arg type="ai" name="idErrors" direction="out"/>
    </method>
    <method name="AboutToShow">
      <arg type="i" name="id" direction="in"/>
      <arg type="b" name="needUpdate" direction="out"/>
    </method>
    <method name="AboutToShowGroup">
      <arg type="ai" name="ids" direction="in"/>
      <arg type="ai" name="updatesNeeded" direction="out"/>
      <arg type="ai" name="idErrors" direction="out"/>
    </method>
    <signal name="ItemsPropertiesUpdated">
      <arg type="a(ia{sv})" name="updatedProps"/>
      <arg type="a(ias)" name="removedProps"/>
    </signal>
    <signal name="LayoutUpdated">
      <arg type="u" name="revision"/>
      <arg type="i" name="parent"/>
    </signal>
  </interface>
</node>
"""

SNI_PATH = "/StatusNotifierItem"
MENU_PATH = "/MenuBar"

COLORS = {                       # pill background (r, g, b) 0..1, white text on top
    "charging": (0.12, 0.48, 0.88),
    "discharging": (0.85, 0.50, 0.00),
    "idle": (0.18, 0.62, 0.27),
    "low": (0.84, 0.19, 0.19),
    "offline": (0.47, 0.47, 0.47),
}

# ----------------------------------------------------------------- state ---
def battery_state(st: dict | None, low_soc: int) -> str:
    if not st or not st.get("connected") or not st.get("summary"):
        return "offline"
    s = st["summary"]
    cur = s.get("current") or 0.0
    if cur > 0.05:
        return "charging"
    if (s.get("soc") or 0) <= low_soc:
        return "low"
    if cur < -0.05:
        return "discharging"
    return "idle"


STATE_LABEL = {
    "charging": "En charge",
    "discharging": "En décharge",
    "idle": "Au repos",
    "low": "Batterie faible",
    "offline": "BMS non connecté",
}


def fmt_duration(hours: float) -> str:
    if hours <= 0 or hours > 999:
        return "–"
    h = int(hours)
    m = int(round((hours - h) * 60))
    if m == 60:
        h, m = h + 1, 0
    return f"{h} h {m:02d}" if h else f"{m} min"


def detail_lines(st: dict | None, state: str) -> list[str]:
    """Plain-text lines shared by the tooltip and the menu."""
    if state == "offline":
        if st is None:
            return ["Le service jk-bms-monitor ne répond pas"]
        return ["Le monitor tourne mais le BMS n'est pas connecté"]
    s = st["summary"]
    cells = st.get("cells") or []
    cur = s.get("current") or 0.0
    lines = [
        f"{s.get('total_voltage', 0):.2f} V   {cur:+.1f} A   {s.get('power', 0):+.0f} W",
        f"Capacité : {s.get('remain_ah', 0):.1f} / {s.get('nominal_ah', 0):.0f} Ah",
    ]
    remain = s.get("remain_ah") or 0.0
    nominal = s.get("nominal_ah") or 0.0
    if cur < -0.05:
        lines.append(f"Autonomie : {fmt_duration(remain / -cur)}")
    elif cur > 0.05 and nominal:
        lines.append(f"Plein dans : {fmt_duration((nominal - remain) / cur)}")
    if cells:
        lines.append(f"Cellules : {min(cells):.3f} – {max(cells):.3f} V  (Δ {s.get('delta_mv', 0):.0f} mV)")
    temps = [t for t in (s.get("temp1"), s.get("temp2")) if t is not None]
    t = " / ".join(f"{x:.1f}" for x in temps)
    lines.append(f"Températures : {t} °C   MOS {s.get('mos_temp', 0):.1f} °C")
    if s.get("balance_action"):
        lines.append(f"Équilibrage : {s.get('balance_current', 0):.2f} A")
    mos = []
    if not s.get("mos_charge", True):
        mos.append("charge coupée")
    if not s.get("mos_discharge", True):
        mos.append("décharge coupée")
    if mos:
        lines.append("MOS : " + ", ".join(mos))
    lines.append(f"Cycles : {s.get('cycles', 0)}   SOH {s.get('soh', 0)} %")
    if s.get("alarm"):
        # bit meanings are not documented upstream: show the raw code, the vendor app decodes it
        lines.append(f"⚠ Alarme BMS : {s.get('alarms_hex')} (détail dans l'appli JK)")
    return lines


# ------------------------------------------------------------------ icon ---
def render_icon(soc: int | None, state: str, height: int) -> tuple[int, int, bytes]:
    """Coloured pill with a battery gauge and the percentage, as SNI ARGB32 (big endian).

    A filled background keeps it readable on light and dark panel themes alike.
    """
    h = height
    text = "?" if soc is None else f"{soc}%"
    font = h * 0.70
    probe = cairo.Context(cairo.ImageSurface(cairo.FORMAT_ARGB32, 1, 1))
    probe.select_font_face("Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
    probe.set_font_size(font)
    text_w = probe.text_extents(text).x_advance
    pad = h * 0.22
    bw = h * 0.36                              # vertical battery glyph
    w = int(pad + bw + pad * 0.8 + text_w + pad + 0.999)

    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, w, h)
    cr = cairo.Context(surf)
    # pill
    rad = h * 0.3
    cr.new_sub_path()
    cr.arc(w - rad, rad, rad, -1.5708, 0)
    cr.arc(w - rad, h - rad, rad, 0, 1.5708)
    cr.arc(rad, h - rad, rad, 1.5708, 3.1416)
    cr.arc(rad, rad, rad, 3.1416, 4.7124)
    cr.close_path()
    cr.set_source_rgb(*COLORS[state])
    cr.fill()

    # battery glyph: outline + fill level, white
    lw = max(1.0, h / 14)
    bx, top, bot = pad, h * 0.24, h * 0.84
    cr.set_source_rgb(1, 1, 1)
    cr.rectangle(bx + bw * 0.3, top - h * 0.07, bw * 0.4, h * 0.07)
    cr.fill()
    cr.set_line_width(lw)
    cr.rectangle(bx + lw / 2, top + lw / 2, bw - lw, bot - top - lw)
    cr.stroke()
    if soc is not None:
        inner = bot - top - 2.5 * lw
        fill = max(lw * 0.6, inner * max(0, min(100, soc)) / 100)
        cr.rectangle(bx + 1.25 * lw, bot - 1.25 * lw - fill, bw - 2.5 * lw, fill)
        cr.fill()

    # text, with a small bolt prefix while charging
    cr.select_font_face("Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
    cr.set_font_size(font)
    ext = cr.text_extents(text)
    cr.move_to(pad + bw + pad * 0.8, h / 2 - ext.y_bearing - ext.height / 2)
    cr.show_text(text)

    surf.flush()
    stride = surf.get_stride()
    data = bytes(surf.get_data())
    out = bytearray(w * h * 4)
    # cairo: native-endian premultiplied ARGB32 (BGRA bytes on little endian) -> big endian ARGB
    for y in range(h):
        row = data[y * stride:y * stride + w * 4]
        o = y * w * 4
        out[o + 0:o + w * 4:4] = row[3::4]   # A
        out[o + 1:o + w * 4:4] = row[2::4]   # R
        out[o + 2:o + w * 4:4] = row[1::4]   # G
        out[o + 3:o + w * 4:4] = row[0::4]   # B
    return w, h, bytes(out)


# ------------------------------------------------------------------- app ---
class Tray:
    def __init__(self, args) -> None:
        self.args = args
        self.status: dict | None = None
        self.state = "offline"
        self.revision = 1
        self.menu_items: list[tuple[int, dict]] = []
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION)
        self.bus_name = f"org.kde.StatusNotifierItem-{os.getpid()}-1"
        self.pixmap = render_icon(None, "offline", args.icon_height)
        self._build_menu()

        sni = Gio.DBusNodeInfo.new_for_xml(SNI_XML).interfaces[0]
        menu = Gio.DBusNodeInfo.new_for_xml(MENU_XML).interfaces[0]
        self.bus.register_object(SNI_PATH, sni, self._sni_call, self._sni_get, None)
        self.bus.register_object(MENU_PATH, menu, self._menu_call, self._menu_get, None)
        Gio.bus_own_name_on_connection(self.bus, self.bus_name, Gio.BusNameOwnerFlags.NONE, None, None)
        # (re)register whenever a watcher appears, e.g. after wf-panel-pi restarts
        Gio.bus_watch_name_on_connection(self.bus, "org.kde.StatusNotifierWatcher",
                                         Gio.BusNameWatcherFlags.NONE, self._register, None)

    # ---- data
    def poll(self) -> bool:
        threading.Thread(target=self._fetch, daemon=True).start()
        return True

    def _fetch(self) -> None:
        try:
            with urllib.request.urlopen(self.args.url.rstrip("/") + "/api/status", timeout=4) as r:
                st = json.load(r)
        except Exception:
            st = None
        GLib.idle_add(self._update, st)

    def _update(self, st: dict | None) -> bool:
        self.status = st
        self.state = battery_state(st, self.args.low_soc)
        soc = None if self.state == "offline" else st["summary"].get("soc")
        self.pixmap = render_icon(soc, self.state, self.args.icon_height)
        self._build_menu()
        for sig in ("NewIcon", "NewToolTip", "NewTitle"):
            self._emit(SNI_PATH, "org.kde.StatusNotifierItem", sig, None)
        self.revision += 1
        self._emit(MENU_PATH, "com.canonical.dbusmenu", "LayoutUpdated",
                   GLib.Variant("(ui)", (self.revision, 0)))
        return False

    def _headline(self) -> str:
        if self.state == "offline":
            return "Batterie : " + STATE_LABEL["offline"]
        return f"Batterie {self.status['summary'].get('soc')} % – {STATE_LABEL[self.state]}"

    # ---- D-Bus helpers
    def _emit(self, path, iface, name, params) -> None:
        try:
            self.bus.emit_signal(None, path, iface, name, params)
        except GLib.Error:
            pass

    def _register(self, *_):
        self.bus.call("org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
                      "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem",
                      GLib.Variant("(s)", (self.bus_name,)), None,
                      Gio.DBusCallFlags.NONE, -1, None, None)

    def open_dashboard(self) -> None:
        subprocess.Popen(["xdg-open", self.args.url], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    # ---- StatusNotifierItem
    def _sni_get(self, conn, sender, path, iface, prop):
        w, h, data = self.pixmap
        pix = [(w, h, data)]
        head = self._headline()
        if prop == "Category":
            return GLib.Variant("s", "Hardware")
        if prop == "Id":
            return GLib.Variant("s", "jkbms-tray")
        if prop == "Title":
            return GLib.Variant("s", head)
        if prop == "Status":
            return GLib.Variant("s", "NeedsAttention" if self.state == "low" else "Active")
        if prop == "WindowId":
            return GLib.Variant("i", 0)
        if prop == "IconName":
            return GLib.Variant("s", "")
        if prop == "IconPixmap":
            return GLib.Variant("a(iiay)", pix)
        if prop == "ToolTip":
            body = "\n".join(GLib.markup_escape_text(l) for l in detail_lines(self.status, self.state))
            return GLib.Variant("(sa(iiay)ss)", ("", [], head, body))
        if prop == "ItemIsMenu":
            return GLib.Variant("b", False)
        if prop == "Menu":
            return GLib.Variant("o", MENU_PATH)
        return None

    def _sni_call(self, conn, sender, path, iface, method, params, inv):
        if method == "Activate":
            self.open_dashboard()
        inv.return_value(None)

    # ---- dbusmenu
    def _build_menu(self) -> None:
        items = [{"label": self._headline(), "enabled": True}]
        items.append({"type": "separator"})
        items += [{"label": l.replace("_", "__"), "enabled": True}
                  for l in detail_lines(self.status, self.state)]
        items.append({"type": "separator"})
        items.append({"label": "Ouvrir le dashboard", "action": "open"})
        items.append({"label": "Actualiser", "action": "refresh"})
        self.menu_items = list(enumerate(items, start=1))

    @staticmethod
    def _props(item: dict) -> dict:
        p = {}
        if item.get("type") == "separator":
            p["type"] = GLib.Variant("s", "separator")
        else:
            p["label"] = GLib.Variant("s", item["label"])
            p["enabled"] = GLib.Variant("b", item.get("enabled", True))
        return p

    def _layout(self):
        children = [GLib.Variant("(ia{sv}av)", (i, self._props(it), [])) for i, it in self.menu_items]
        return (0, {"children-display": GLib.Variant("s", "submenu")}, children)

    def _menu_get(self, conn, sender, path, iface, prop):
        return {"Version": GLib.Variant("u", 3), "TextDirection": GLib.Variant("s", "ltr"),
                "Status": GLib.Variant("s", "normal"), "IconThemePath": GLib.Variant("as", [])}.get(prop)

    def _menu_call(self, conn, sender, path, iface, method, params, inv):
        if method == "GetLayout":
            inv.return_value(GLib.Variant("(u(ia{sv}av))", (self.revision, self._layout())))
        elif method == "GetGroupProperties":
            ids = params.unpack()[0]
            out = [(i, self._props(it)) for i, it in self.menu_items if not ids or i in ids]
            inv.return_value(GLib.Variant("(a(ia{sv}))", (out,)))
        elif method == "GetProperty":
            i, name = params.unpack()
            props = self._props(dict(self.menu_items).get(i, {"label": ""}))
            inv.return_value(GLib.Variant("(v)", (props.get(name, GLib.Variant("s", "")),)))
        elif method == "Event":
            i, event, _data, _ts = params.unpack()
            if event == "clicked":
                action = dict(self.menu_items).get(i, {}).get("action")
                if action == "open":
                    self.open_dashboard()
                elif action == "refresh":
                    self.poll()
            inv.return_value(None)
        elif method == "EventGroup":
            for i, event, _d, _ts in params.unpack()[0]:
                if event == "clicked" and dict(self.menu_items).get(i, {}).get("action") == "open":
                    self.open_dashboard()
            inv.return_value(GLib.Variant("(ai)", ([],)))
        elif method == "AboutToShow":
            inv.return_value(GLib.Variant("(b)", (False,)))
        elif method == "AboutToShowGroup":
            inv.return_value(GLib.Variant("(aiai)", ([], [])))
        else:
            inv.return_value(None)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--url", default=os.environ.get("JKBMS_URL", "http://localhost:8000"),
                    help="address of jk-bms-monitor (default http://localhost:8000)")
    ap.add_argument("--interval", type=float, default=5, help="seconds between updates (default 5)")
    ap.add_argument("--low-soc", type=int, default=20, help="percent shown in red below this (default 20)")
    ap.add_argument("--icon-height", type=int, default=32, help="icon pixmap height in px (default 32)")
    args = ap.parse_args()

    tray = Tray(args)
    tray.poll()
    GLib.timeout_add(int(args.interval * 1000), tray.poll)
    GLib.MainLoop().run()


if __name__ == "__main__":
    main()
