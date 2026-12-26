# Builds libjkbms_pi.so against the system wxWidgets (same as the distribution's OpenCPN).
# Needs: build-essential libwxgtk3.2-dev libgl-dev
CXX      ?= g++
CXXFLAGS ?= -O2 -g0
CXXFLAGS += -std=c++17 -fPIC -fvisibility=default -Wall -Wno-unused-parameter -Iinclude $(shell wx-config --cxxflags)
LDLIBS   := $(shell wx-config --libs core,base) -lGL
PLUGIN_DIR ?= $(HOME)/.local/lib/opencpn

libjkbms_pi.so: src/jkbms_pi.cpp include/ocpn_plugin.h
	$(CXX) $(CXXFLAGS) -shared -o $@ $< $(LDLIBS)

install: libjkbms_pi.so
	install -D -m644 libjkbms_pi.so $(PLUGIN_DIR)/libjkbms_pi.so

uninstall:
	rm -f $(PLUGIN_DIR)/libjkbms_pi.so

clean:
	rm -f libjkbms_pi.so

.PHONY: install uninstall clean
