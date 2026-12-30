CXXFLAGS ?= -O2 -g
CXXWARNINGS := -Wall -Wextra -Wpedantic
CPPFLAGS += -Ibuild $(shell pkg-config --cflags wayland-client cairo xkbcommon)
LDLIBS += $(shell pkg-config --libs wayland-client cairo xkbcommon)
PREFIX ?= /usr/local
DATADIR ?= $(PREFIX)/share
MANDIR ?= $(DATADIR)/man
APP_ID := io.github.ivankosk0v.Shotline
PROTOCOLS := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
XML := $(wildcard protocols/*.xml) \
       $(foreach p,ext-image-capture-source ext-image-copy-capture ext-data-control ext-foreign-toplevel-list cursor-shape,$(wildcard $(PROTOCOLS)/staging/$(p)/*-v*.xml)) \
       $(PROTOCOLS)/stable/tablet/tablet-v2.xml $(PROTOCOLS)/stable/viewporter/viewporter.xml $(PROTOCOLS)/stable/xdg-shell/xdg-shell.xml
VPATH := $(sort $(dir $(XML)))
NAMES := $(basename $(notdir $(XML)))
HEADERS := $(addprefix build/,$(addsuffix .h,$(NAMES)))
GENERATED := $(addprefix build/,$(addsuffix .o,$(NAMES)))
SOURCES := $(wildcard src/*.cpp)
OBJECTS := $(patsubst src/%.cpp,build/%.o,$(SOURCES))

all: build/shotline

build/shotline: $(OBJECTS) $(GENERATED)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

build:
	mkdir -p $@

build/%.h: %.xml | build
	wayland-scanner client-header '$<' '$@'

build/%.c: %.xml | build
	wayland-scanner private-code '$<' '$@'

build/%.o: src/%.cpp $(HEADERS) | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(CXXWARNINGS) -std=c++20 -MMD -MP -c '$<' -o '$@'

build/%.o: build/%.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c '$<' -o '$@'

install: build/shotline
	install -Dm755 $< '$(DESTDIR)$(PREFIX)/bin/shotline'
	install -Dm644 data/$(APP_ID).desktop '$(DESTDIR)$(DATADIR)/applications/$(APP_ID).desktop'
	install -Dm644 data/$(APP_ID).svg '$(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/$(APP_ID).svg'
	install -Dm644 data/$(APP_ID).png '$(DESTDIR)$(DATADIR)/icons/hicolor/48x48/apps/$(APP_ID).png'
	touch '$(DESTDIR)$(DATADIR)/icons/hicolor'
	install -Dm644 docs/shotline.1 '$(DESTDIR)$(MANDIR)/man1/shotline.1'

clean:
	rm -rf build

-include $(OBJECTS:.o=.d)
.PHONY: all install clean check check-hyprland

check: build/shotline
	sh tests/cli.sh ./build/shotline

build/wlr-virtual-pointer-unstable-v1.h: tests/wlr-virtual-pointer-unstable-v1.xml | build
	wayland-scanner client-header '$<' '$@'

build/wlr-virtual-pointer-unstable-v1.c: tests/wlr-virtual-pointer-unstable-v1.xml | build
	wayland-scanner private-code '$<' '$@'

build/test-drag: tests/drag.c build/wlr-virtual-pointer-unstable-v1.c build/wlr-virtual-pointer-unstable-v1.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(CXXWARNINGS) $(LDFLAGS) $(filter %.c,$^) $(LDLIBS) -o $@

build/test-drop: tests/drop.cpp build/wayland.o $(GENERATED)
	$(CXX) $(CPPFLAGS) -Isrc $(CXXFLAGS) $(CXXWARNINGS) -std=c++20 $(LDFLAGS) $^ $(LDLIBS) -o $@

build/test-pin-fault.so: tests/pin-fault.c | build
	$(CC) $(CFLAGS) $(CXXWARNINGS) -fPIC -shared $(LDFLAGS) $< -ldl -o $@

check-hyprland: build/shotline build/test-drag build/test-drop build/test-pin-fault.so
	python3 tests/hyprland.py ./build/shotline ./build/test-drag
