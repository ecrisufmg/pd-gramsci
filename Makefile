# pd-gramsci - General Resources and Apparatuses for Modeling, Sketching and Composing Interactions
#
#   make          builds the externals into dist/gramsci/ (the folder to copy into the Pd/PlugData externals folder, or to add to its search path)
#   make clean    removes the binaries of the target platform
#
# Sources in src/, output and test material (help files, examples) in dist/, intermediate objects in build/.
# Each platform has its own extension, so the three fit in the same folder:
#   gr.knob.d_fat      macOS universal (arm64 and x86_64)
#   gr.knob.l_amd64    Linux
#   gr.knob.m_amd64    Windows
#
# Variables: PLATFORM=darwin|linux|windows (target; default: the current system), MAC_ARCHS, MACOS_MIN,
# MOVIE_CFLAGS (Linux, FFmpeg headers), PD_DLL and WEBVIEW2_DIR (Windows). Cross compiling: PLATFORM and the CXX of the target compiler.

SRC  := src
DIST := dist/gramsci
STRIP_DEBUG ?= 1
CXXFLAGS = -std=c++17 -O3 -fPIC -Wall -Wextra -I$(SRC)/third_party/pd -I$(SRC)/core -I$(SRC)/third_party/vorbis/include $(ARCHFLAGS)

UNAME_S := $(shell uname -s)
PLATFORM ?= $(if $(filter Darwin,$(UNAME_S)),darwin,$(if $(filter Linux,$(UNAME_S)),linux,windows))

ifeq ($(PLATFORM),darwin)
    # universal by default; MAC_ARCHS=arm64 builds a single architecture
    MAC_ARCHS ?= arm64 x86_64
    MACOS_MIN ?= 11.0
    ARCHFLAGS := $(foreach a,$(MAC_ARCHS),-arch $(a)) -mmacosx-version-min=$(MACOS_MIN)
    ifeq ($(words $(MAC_ARCHS)),1)
        EXT := d_$(subst x86_64,amd64,$(MAC_ARCHS))
    else
        EXT := d_fat
    endif
    LEGACY_EXT := pd_darwin
    # the host has one name for any MAC_ARCHS: it is always universal
    HOST_ARCHFLAGS := -arch arm64 -arch x86_64 -mmacosx-version-min=$(MACOS_MIN)
    LDFLAGS := -bundle -undefined dynamic_lookup -lpthread -framework CoreText -framework CoreGraphics -framework CoreFoundation
    ifeq ($(STRIP_DEBUG),1)
        LDFLAGS += -Wl,-dead_strip -Wl,-S -Wl,-x
        MAC_HOST_STRIP_FLAGS := -Wl,-dead_strip -Wl,-S -Wl,-x
    endif
    AUDIO_LDFLAGS := $(LDFLAGS) -framework AudioToolbox -framework CoreFoundation
    WEBVIEW_HOST := $(DIST)/webview_host
    WEBVIEW_TARGETS := $(DIST)/webview_host $(DIST)/gr.webview.$(EXT)
    # numbox, clock, agent: keyboard capture for typing (AppKit), see src/core/gr_keymon.h
    NUMBOX_EXTRA_OBJ = $(OBJDIR)/gr_keymon_mac.o
    NUMBOX_EXTRA_DEPS = $(OBJDIR)/gr_keymon_mac.o
    NUMBOX_EXTRA_LD := -framework Cocoa -framework Carbon
    # native properties panel in PlugData (AppKit), see src/core/gr_props.h; objects with
    # declareProperties() use $(PROPS_FLAGS) $(call PROPS_O,<source>) and $(PROPS_LD)
    PROPS_FLAGS := -DGR_PROPS_NATIVE
    # one object file per external: the Objective-C classes get their own names in each binary
    PROPS_O = $(OBJDIR)/gr_props_$(1).o
    PROPS_LD := -framework Cocoa
    CLEAN_EXTRA := $(DIST)/webview_host
    # movie~: AVFoundation, ImageIO and Accelerate (macOS only)
    MOVIE_TARGETS := $(DIST)/gr.movie~.$(EXT)
    MOVIE_OBJ = $(OBJDIR)/gr_movie_mac.o
    MOVIE_LD := -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework ImageIO -framework Accelerate
else ifeq ($(PLATFORM),linux)
    # architecture of the compiler (x86_64-linux-gnu -> amd64)
    MACHINE := $(firstword $(subst -, ,$(shell $(CXX) -dumpmachine)))
    ARCH := $(patsubst x86_64,amd64,$(patsubst aarch64,arm64,$(patsubst i%86,i386,$(patsubst armv%,arm,$(MACHINE)))))
    EXT := l_$(ARCH)
    LEGACY_EXT := pd_linux
    LDFLAGS := -shared -lpthread
    ifeq ($(STRIP_DEBUG),1)
        CXXFLAGS += -ffunction-sections -fdata-sections
        LDFLAGS += -Wl,--gc-sections -s
        LINUX_HOST_STRIP_FLAGS := -ffunction-sections -fdata-sections -Wl,--gc-sections -s
    endif
    AUDIO_LDFLAGS := $(LDFLAGS)
    CLEAN_EXTRA := $(DIST)/webview_host.l_$(ARCH)
    PKG_CONFIG ?= pkg-config
    # webview: WebKitGTK helper process (src/webview/webview_host_gtk.cpp); without the development
    # packages the target is skipped
    WEBKITGTK := webkit2gtk-4.1 gtk+-3.0
    ifeq ($(shell $(PKG_CONFIG) --exists $(WEBKITGTK) && echo yes),yes)
        WEBVIEW_HOST := $(DIST)/webview_host.l_$(ARCH)
        WEBVIEW_TARGETS = $(WEBVIEW_HOST) $(DIST)/gr.webview.$(EXT)
    else
        WEBVIEW_TARGETS :=
        $(warning WebKitGTK (webkit2gtk-4.1) not found by pkg-config: gr.webview will not be built)
    endif
    # movie~: FFmpeg libraries (src/core/gr_movie_linux.cpp); without the development packages the
    # target is skipped
    FFMPEG := libavformat libavcodec libavutil libswscale libswresample
    ifeq ($(shell $(PKG_CONFIG) --exists $(FFMPEG) && echo yes),yes)
        MOVIE_TARGETS := $(DIST)/gr.movie~.$(EXT)
        MOVIE_OBJ = $(OBJDIR)/gr_movie_linux.o
        MOVIE_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(FFMPEG))
        # no -lav*: the external loads the libraries at run time (see the source)
        MOVIE_LD := -ldl
    else
        $(warning FFmpeg not found by pkg-config: gr.movie~ will not be built)
    endif
else
    # Windows (MSYS2 UCRT64): links against Pd's pd.dll (PlugData resolves "pd.dll" with its own Pd.dll)
    EXT := m_amd64
    LEGACY_EXT := dll
    PD_DLL ?= C:/Program Files/Pd/bin/pd.dll
    CXXFLAGS += -D_USE_MATH_DEFINES
    LDFLAGS := -shared -static -static-libgcc -static-libstdc++ "$(PD_DLL)"
    ifeq ($(STRIP_DEBUG),1)
        CXXFLAGS += -ffunction-sections -fdata-sections
        LDFLAGS += -s -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--as-needed
        WIN_HOST_STRIP_FLAGS := -ffunction-sections -fdata-sections -s -Wl,--gc-sections -Wl,--exclude-libs,ALL
    endif
    AUDIO_LDFLAGS := $(LDFLAGS)
    CLEAN_EXTRA := $(DIST)/webview_host.exe $(DIST)/WebView2Loader.dll
    WEBVIEW_TARGETS :=
    # webview: WebView2 helper process (src/webview/webview_host_win.cpp). Needs the SDK in
    # src/third_party/webview2/ (python tools/get_webview2.py); without it the target is skipped.
    WEBVIEW2_DIR ?= $(SRC)/third_party/webview2
    ifneq ($(wildcard $(WEBVIEW2_DIR)/WebView2.h),)
        WEBVIEW_HOST := $(DIST)/webview_host.exe
        WEBVIEW_TARGETS := $(DIST)/webview_host.exe $(DIST)/WebView2Loader.dll $(DIST)/gr.webview.$(EXT)
    endif
    # movie~: Media Foundation e WIC (src/core/gr_movie_win.cpp)
    MOVIE_TARGETS := $(DIST)/gr.movie~.$(EXT)
    MOVIE_OBJ = $(OBJDIR)/gr_movie_win.o
    MOVIE_LD := -lmfplat -lmfreadwrite -lmfuuid -lole32 -lwindowscodecs -lpropsys -luuid
    OSC_LD := -lws2_32
endif

# one directory per platform: objects of different architectures never mix
OBJDIR := build/$(EXT)

CORE := $(SRC)/core/gramsci.hpp $(SRC)/core/gr_theme.h $(SRC)/core/gr_host.hpp $(SRC)/core/gr_filedrop.h $(SRC)/core/gr_inter_widths.h $(SRC)/core/gr_uifont.h $(SRC)/core/gr_stb.h $(SRC)/third_party/stb/stb_truetype.h
# shared look of the transports: whatever includes it must be rebuilt when it changes
TRANSPORT := $(SRC)/core/gr_transport.h
# draggable points on a plane / sphere: spat.2d (pan2d_ctl), nodes, spat.3d, spat.speakers
PLANE := $(SRC)/core/gr_plane.h
SPHERE := $(SRC)/core/gr_sphere.h $(SRC)/core/gr_amb.h $(SRC)/core/gr_amb_design.h $(SRC)/core/gr_panlaw.h $(SRC)/core/gr_spk.h $(SRC)/core/gr_scene.h
# agent: object, files read by its helper processes (src/agent/, copied to dist/gramsci/gr_agent/) and the helper
# with the native window (macOS; Windows with the WebView2 SDK). Linux uses the Python helper.
AGENT_FILES := $(addprefix $(DIST)/gr_agent/,ui.html rules.json system_prompt.txt explain_prompt.txt gr_agent_host.py NOTICE.md SAFETY.md \
	catalog/vanilla.json catalog/gramsci.json catalog/else.json locales/en.json locales/pt-BR.json locales/es.json)
AGENT_TARGETS := $(DIST)/gr.agent.$(EXT) $(AGENT_FILES)
CLEAN_EXTRA += $(AGENT_FILES)
# keyboard capture of the inline prompt field in PlugData (src/core/gr_keymon.h): macOS and Windows
AGENT_KEY_OBJ = $(NUMBOX_EXTRA_OBJ)
ifeq ($(PLATFORM),darwin)
    AGENT_TARGETS += $(DIST)/gr_agent_host
    CLEAN_EXTRA += $(DIST)/gr_agent_host
else ifeq ($(PLATFORM),linux)
    AGENT_LD := -ldl
    # native window of gr.agent (WebKitGTK, src/agent/agent_host_gtk.cpp); without WebKitGTK: @mode python
    ifneq ($(WEBVIEW_HOST),)
        AGENT_TARGETS += $(DIST)/gr_agent_host.l_$(ARCH)
        CLEAN_EXTRA += $(DIST)/gr_agent_host.l_$(ARCH)
    endif
else
    CLEAN_EXTRA += $(DIST)/gr_agent_host.exe
    AGENT_KEY_OBJ = $(OBJDIR)/gr_keymon_win.o
    AGENT_KEY_FLAGS := -DGR_KEYMON_WIN
    ifneq ($(wildcard $(WEBVIEW2_DIR)/WebView2.h),)
        AGENT_TARGETS += $(DIST)/gr_agent_host.exe $(DIST)/WebView2Loader.dll
    endif
endif

TARGETS := $(DIST)/gr.slider.$(EXT) $(DIST)/gr.gain~.$(EXT) $(DIST)/gr.g~.$(EXT) $(DIST)/gr.radar.$(EXT) $(DIST)/gr.playlist~.$(EXT) $(DIST)/gr.ddmenu.$(EXT) $(DIST)/gr.rslider.$(EXT) $(DIST)/gr.vu.$(EXT) $(DIST)/gr.clock.$(EXT) $(DIST)/gr.cue.$(EXT) $(DIST)/gr.numbox.$(EXT) $(DIST)/gr.f.$(EXT) $(DIST)/gr.message.$(EXT) $(DIST)/gr.m.$(EXT) $(DIST)/gr.list.$(EXT) $(DIST)/gr.l.$(EXT) $(DIST)/gr.play_ctl.$(EXT) $(DIST)/gr.rec_ctl.$(EXT) $(DIST)/gr.amb.enc~.$(EXT) $(DIST)/gr.amb.dec~.$(EXT) $(DIST)/gr.amb.binaural~.$(EXT) $(DIST)/gr.amb.rot~.$(EXT) $(DIST)/gr.amb.manipulate~.$(EXT) $(DIST)/gr.amb.mic~.$(EXT) $(DIST)/gr.amb.conv~.$(EXT) $(DIST)/gr.amb.tofx~.$(EXT) $(DIST)/gr.amb.fromfx~.$(EXT) $(DIST)/gr.spat.speakers.$(EXT) $(DIST)/gr.spat.3d.$(EXT) $(DIST)/gr.spat.phys.$(EXT) $(DIST)/gr.spat.2d.$(EXT) $(DIST)/gr.spat.pan~.$(EXT) $(DIST)/gr.soundview~.$(EXT) $(DIST)/gr.sonogram~.$(EXT) $(DIST)/gr.buf~.$(EXT) $(DIST)/gr.play~.$(EXT) $(DIST)/gr.rec~.$(EXT) $(DIST)/gr.diskrec~.$(EXT) $(DIST)/gr.toggle.$(EXT) $(DIST)/gr.tgl.$(EXT) $(DIST)/gr.button.$(EXT) $(DIST)/gr.knob.$(EXT) $(DIST)/gr.tab.$(EXT) $(DIST)/gr.ctl.$(EXT) $(DIST)/gr.radio.$(EXT) $(DIST)/gr.checkbox.$(EXT) $(DIST)/gr.prop.$(EXT) $(DIST)/gr.text.$(EXT) $(DIST)/gr.svg.$(EXT) $(DIST)/gr.panel.$(EXT) $(DIST)/gr.config.$(EXT) $(DIST)/gr.amsci.$(EXT) $(DIST)/gr.piano.$(EXT) $(DIST)/gr.colorpicker.$(EXT) $(DIST)/gr.seq.$(EXT) $(DIST)/gr.mtx_ctl.$(EXT) $(DIST)/gr.filter_ctl.$(EXT) $(DIST)/gr.eq~.$(EXT) $(DIST)/gr.pan2d_ctl.$(EXT) $(DIST)/gr.nodes.$(EXT) $(DIST)/gr.multislider.$(EXT) $(DIST)/gr.shift~.$(EXT) $(DIST)/gr.bus~.$(EXT) $(DIST)/gr.mco~.$(EXT) $(DIST)/gr.amb.fdnreverb~.$(EXT) $(DIST)/gr.bufgrain~.$(EXT) $(DIST)/gr.amb.bufgrain~.$(EXT) $(DIST)/gr.sustain~.$(EXT) $(DIST)/gr.amb.sustain~.$(EXT) $(DIST)/gr.osc.send.$(EXT) $(DIST)/gr.osc.receive.$(EXT) $(DIST)/gr.osc.route.$(EXT) $(DIST)/gr.osc.monitor.$(EXT) $(DIST)/gr.mci~.$(EXT) $(DIST)/gr.adc~.$(EXT) $(DIST)/gr.dac~.$(EXT) $(DIST)/gr.patchbay~.$(EXT) $(DIST)/gr.preset.$(EXT) $(DIST)/gr.oscil.$(EXT) $(DIST)/gr.oscil~.$(EXT) $(DIST)/gr.line.$(EXT) $(DIST)/gr.line~.$(EXT) $(DIST)/gr.send~.$(EXT) $(DIST)/gr.s~.$(EXT) $(DIST)/gr.receive~.$(EXT) $(DIST)/gr.r~.$(EXT) $(DIST)/gr.phys.exc~.$(EXT) $(DIST)/gr.phys.mallet~.$(EXT) $(DIST)/gr.phys.exc.mallet~.$(EXT) $(DIST)/gr.phys.pluck~.$(EXT) $(DIST)/gr.phys.exc.pluck~.$(EXT) $(DIST)/gr.phys.exc.grain~.$(EXT) $(DIST)/gr.phys.exc.noise~.$(EXT) $(DIST)/gr.phys.gen~.$(EXT) $(DIST)/gr.phys.gen.jet~.$(EXT) $(DIST)/gr.phys.gen.reed~.$(EXT) $(DIST)/gr.phys.gen.freereed~.$(EXT) $(DIST)/gr.phys.gen.lip~.$(EXT) $(DIST)/gr.phys.gen.vocal~.$(EXT) $(DIST)/gr.phys.med~.$(EXT) $(DIST)/gr.phys.med.bow~.$(EXT) $(DIST)/gr.phys.med.hammer~.$(EXT) $(DIST)/gr.phys.med.plectrum~.$(EXT) $(DIST)/gr.phys.med.contact~.$(EXT) $(DIST)/gr.phys.tx.pickup~.$(EXT) $(DIST)/gr.phys.tx.driver~.$(EXT) $(DIST)/gr.phys.prim~.$(EXT) $(DIST)/gr.phys.prim.mass~.$(EXT) $(DIST)/gr.phys.prim.spring~.$(EXT) $(DIST)/gr.phys.prim.damper~.$(EXT) $(DIST)/gr.phys.res~.$(EXT) $(DIST)/gr.phys.res.string~.$(EXT) $(DIST)/gr.phys.res.bore~.$(EXT) $(DIST)/gr.phys.res.bar~.$(EXT) $(DIST)/gr.phys.res.plate~.$(EXT) $(DIST)/gr.phys.res.modal~.$(EXT) $(DIST)/gr.phys.res.cavity~.$(EXT) $(DIST)/gr.phys.res.spring~.$(EXT) $(DIST)/gr.phys.res.fdn~.$(EXT) $(DIST)/gr.phys.cpl.bridge~.$(EXT) $(DIST)/gr.phys.cpl.junction~.$(EXT) $(DIST)/gr.phys.cpl.sympathetic~.$(EXT) $(DIST)/gr.phys.shp.formant~.$(EXT) $(DIST)/gr.phys.shp.env~.$(EXT) $(DIST)/gr.phys.ctl.tonehole~.$(EXT) $(DIST)/gr.phys.ctl.valve~.$(EXT) $(DIST)/gr.phys.acc.mute~.$(EXT) $(DIST)/gr.phys.acc.damper~.$(EXT) $(DIST)/gr.phys.acc.prep~.$(EXT) $(DIST)/gr.phys.tube~.$(EXT) $(DIST)/gr.phys.plate~.$(EXT) $(DIST)/gr.phys.string~.$(EXT) $(DIST)/gr.phys.bore~.$(EXT) $(DIST)/gr.phys.couple~.$(EXT) $(DIST)/gr.phys.junction~.$(EXT) $(DIST)/gr.phys.fdnbody~.$(EXT) $(DIST)/gr.phys.rad~.$(EXT) $(DIST)/gr.phys.bow~.$(EXT) $(DIST)/gr.phys.bowed~.$(EXT) $(DIST)/gr.phys.modal~.$(EXT) $(DIST)/gr.phys.reed~.$(EXT) $(DIST)/gr.phys.flute~.$(EXT) $(DIST)/gr.phys.jet~.$(EXT) $(DIST)/gr.phys.freereed~.$(EXT) $(WEBVIEW_TARGETS) $(MOVIE_TARGETS) $(AGENT_TARGETS)

# gr.osc.control (OSC view of the objects of a patch) and gr.net.server (web page and WebSocket bridge).
# The server runs in a helper process.
TARGETS += $(DIST)/gr.osc.control.$(EXT)
ifeq ($(PLATFORM),darwin)
    SERVER_HOST := $(DIST)/gr_server_host
else ifeq ($(PLATFORM),linux)
    SERVER_HOST := $(DIST)/gr_server_host.l_amd64
else
    SERVER_HOST := $(DIST)/gr_server_host.exe
endif
ifneq ($(SERVER_HOST),)
    TARGETS += $(DIST)/gr.net.server.$(EXT) $(SERVER_HOST)
    CLEAN_EXTRA += $(SERVER_HOST)
endif

.DEFAULT_GOAL := all
-include local.mk

# 'all' is declared at the end of the file: its prerequisites are expanded where the rule is read, after every 'TARGETS +='

# gr.oscil and gr.oscil~, no graphical interface: the same source under both names
$(DIST)/gr.oscil.$(EXT) $(DIST)/gr.oscil~.$(EXT): $(SRC)/objects/oscil.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

# gr.line and gr.line~, no graphical interface: the same source under both names
$(DIST)/gr.line.$(EXT) $(DIST)/gr.line~.$(EXT): $(SRC)/objects/line.cpp $(SRC)/core/gr_easing.h
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

# gr.send~ (gr.s~) and gr.receive~ (gr.r~), no graphical interface
$(DIST)/gr.send~.$(EXT) $(DIST)/gr.s~.$(EXT) $(DIST)/gr.receive~.$(EXT) $(DIST)/gr.r~.$(EXT): $(SRC)/objects/send_tilde.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

# Physical modeling objects: a compact box and a properties panel (gr_phys_box.h)
PHYS_COMMON_DEPS := $(CORE) $(SRC)/core/gr_phys.h $(SRC)/core/gr_phys_box.h $(SRC)/core/gr_phys_link.h $(SRC)/core/gr_phys_modules.h $(SRC)/core/gr_material.h $(SRC)/core/gr_props.h $(SRC)/core/gr_numedit.h $(SRC)/core/gr_controls.h $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ)

$(DIST)/gr.phys.exc~.$(EXT): $(SRC)/objects/phys_exc_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_exc_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_exc_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.exc.mallet~.$(EXT): $(SRC)/objects/phys_mallet_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_exc_mallet_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_exc_mallet_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.mallet~.$(EXT): $(SRC)/objects/phys_mallet_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_mallet_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_mallet_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.exc.pluck~.$(EXT): $(SRC)/objects/phys_pluck_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_exc_pluck_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_exc_pluck_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.pluck~.$(EXT): $(SRC)/objects/phys_pluck_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_pluck_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_pluck_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.exc.grain~.$(EXT): $(SRC)/objects/phys_exc_grain_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_exc_grain_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_exc_grain_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.exc.noise~.$(EXT): $(SRC)/objects/phys_exc_noise_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_exc_noise_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_exc_noise_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.gen~.$(EXT): $(SRC)/objects/phys_gen_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(call PROPS_O,phys_gen_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_gen_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.gen.jet~.$(EXT): $(SRC)/objects/phys_jet_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(SRC)/core/gr_jet_link.h $(call PROPS_O,phys_gen_jet_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_gen_jet_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.jet~.$(EXT): $(SRC)/objects/phys_jet_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(SRC)/core/gr_jet_link.h $(call PROPS_O,phys_jet_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_jet_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.gen.reed~.$(EXT): $(SRC)/objects/phys_gen_reed_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(call PROPS_O,phys_gen_reed_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_gen_reed_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.gen.freereed~.$(EXT): $(SRC)/objects/phys_gen_freereed_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(call PROPS_O,phys_gen_freereed_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_gen_freereed_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.gen.lip~.$(EXT): $(SRC)/objects/phys_gen_lip_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(call PROPS_O,phys_gen_lip_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_gen_lip_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.gen.vocal~.$(EXT): $(SRC)/objects/phys_gen_vocal_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(call PROPS_O,phys_gen_vocal_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_gen_vocal_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.med~.$(EXT): $(SRC)/objects/phys_med_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_med_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_med_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.med.bow~.$(EXT): $(SRC)/objects/phys_bow_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_med_bow_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_med_bow_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.bow~.$(EXT): $(SRC)/objects/phys_bow_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_bow_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_bow_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.med.hammer~.$(EXT): $(SRC)/objects/phys_med_hammer_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_med_hammer_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_med_hammer_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.med.plectrum~.$(EXT): $(SRC)/objects/phys_med_plectrum_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_med_plectrum_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_med_plectrum_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.med.contact~.$(EXT): $(SRC)/objects/phys_med_contact_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_med_contact_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_med_contact_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.tx.pickup~.$(EXT): $(SRC)/objects/phys_tx_pickup_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_tx_pickup_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_tx_pickup_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.tx.driver~.$(EXT): $(SRC)/objects/phys_tx_driver_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_tx_driver_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_tx_driver_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.prim~.$(EXT): $(SRC)/objects/phys_prim_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_prim_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_prim_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.prim.mass~.$(EXT): $(SRC)/objects/phys_prim_mass_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_prim_mass_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_prim_mass_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.prim.spring~.$(EXT): $(SRC)/objects/phys_prim_spring_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_prim_spring_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_prim_spring_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.prim.damper~.$(EXT): $(SRC)/objects/phys_prim_damper_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_prim_damper_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_prim_damper_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.res~.$(EXT): $(SRC)/objects/phys_res_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(SRC)/core/gr_tube.h $(SRC)/core/gr_modal.h $(call PROPS_O,phys_res_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_res_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.res.bar~.$(EXT): $(SRC)/objects/phys_tube_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_res_bar_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_res_bar_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.tube~.$(EXT): $(SRC)/objects/phys_tube_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_tube_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_tube_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.res.plate~.$(EXT): $(SRC)/objects/phys_plate_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_res_plate_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_res_plate_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.plate~.$(EXT): $(SRC)/objects/phys_plate_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_plate_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_plate_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.res.string~.$(EXT): $(SRC)/objects/phys_string_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_res_string_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_res_string_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.string~.$(EXT): $(SRC)/objects/phys_string_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_string_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_string_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.res.bore~.$(EXT): $(SRC)/objects/phys_bore_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(SRC)/core/gr_jet_link.h $(SRC)/core/gr_tube.h $(call PROPS_O,phys_res_bore_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_res_bore_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.bore~.$(EXT): $(SRC)/objects/phys_bore_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(SRC)/core/gr_jet_link.h $(SRC)/core/gr_tube.h $(call PROPS_O,phys_bore_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_bore_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.res.modal~.$(EXT): $(SRC)/objects/phys_modal_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_modal.h $(call PROPS_O,phys_res_modal_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_res_modal_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.modal~.$(EXT): $(SRC)/objects/phys_modal_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_modal.h $(call PROPS_O,phys_modal_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_modal_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.res.cavity~.$(EXT): $(SRC)/objects/phys_res_cavity_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_res_cavity_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_res_cavity_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.res.spring~.$(EXT): $(SRC)/objects/phys_res_spring_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_res_spring_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_res_spring_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.res.fdn~.$(EXT): $(SRC)/objects/phys_fdnbody_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_res_fdn_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_res_fdn_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.fdnbody~.$(EXT): $(SRC)/objects/phys_fdnbody_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_fdnbody_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_fdnbody_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.cpl.bridge~.$(EXT): $(SRC)/objects/phys_couple_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_cpl_bridge_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_cpl_bridge_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.couple~.$(EXT): $(SRC)/objects/phys_couple_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_couple_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_couple_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.cpl.junction~.$(EXT): $(SRC)/objects/phys_junction_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_cpl_junction_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_cpl_junction_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)
$(DIST)/gr.phys.junction~.$(EXT): $(SRC)/objects/phys_junction_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_junction_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_junction_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.cpl.sympathetic~.$(EXT): $(SRC)/objects/phys_cpl_sympathetic_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_cpl_sympathetic_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_cpl_sympathetic_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.shp.formant~.$(EXT): $(SRC)/objects/phys_shp_formant_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_shp_formant_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_shp_formant_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.shp.env~.$(EXT): $(SRC)/objects/phys_shp_env_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_shp_env_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_shp_env_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.ctl.tonehole~.$(EXT): $(SRC)/objects/phys_ctl_tonehole_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_ctl_tonehole_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_ctl_tonehole_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.ctl.valve~.$(EXT): $(SRC)/objects/phys_ctl_valve_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_ctl_valve_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_ctl_valve_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.acc.mute~.$(EXT): $(SRC)/objects/phys_acc_mute_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_acc_mute_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_acc_mute_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.acc.damper~.$(EXT): $(SRC)/objects/phys_acc_damper_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_acc_damper_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_acc_damper_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.acc.prep~.$(EXT): $(SRC)/objects/phys_acc_prep_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_acc_prep_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_acc_prep_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.rad~.$(EXT): $(SRC)/objects/phys_rad_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_rad_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_rad_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.bowed~.$(EXT): $(SRC)/objects/phys_bowed_tilde.cpp $(PHYS_COMMON_DEPS) $(call PROPS_O,phys_bowed_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_bowed_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.reed~.$(EXT): $(SRC)/objects/phys_reed_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(SRC)/core/gr_wind_box.h $(call PROPS_O,phys_reed_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_reed_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.flute~.$(EXT): $(SRC)/objects/phys_flute_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(SRC)/core/gr_wind_box.h $(call PROPS_O,phys_flute_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_flute_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.phys.freereed~.$(EXT): $(SRC)/objects/phys_freereed_tilde.cpp $(PHYS_COMMON_DEPS) $(SRC)/core/gr_wind.h $(SRC)/core/gr_wind_box.h $(call PROPS_O,phys_freereed_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,phys_freereed_tilde) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.amb.enc~.$(EXT): $(SRC)/objects/amb_enc_tilde.cpp $(SRC)/core/gr_amb.h $(SRC)/core/gr_ramp.h $(SRC)/core/gr_scene.h $(SRC)/core/gr_spk.h
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

# Ambisonics decoders, a small box with meters and mute (gr_dec_box.h); gr.amb.binaural~ reads its filters from
# dist/gramsci/gr_amb/
DEC_BOX_DEPS := $(CORE) $(SRC)/core/gr_dec_box.h $(SRC)/core/gr_gate.h $(SRC)/core/gr_props.h

$(DIST)/gr.amb.dec~.$(EXT): $(SRC)/objects/amb_dec_tilde.cpp $(DEC_BOX_DEPS) $(SRC)/core/gr_amb.h $(SRC)/core/gr_amb_design.h $(SRC)/core/gr_bass.h $(SRC)/core/gr_scene.h $(SRC)/core/gr_spk.h $(SRC)/third_party/nlohmann/json.hpp $(call PROPS_O,amb_dec_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,amb_dec_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.amb.binaural~.$(EXT): $(SRC)/objects/amb_binaural_tilde.cpp $(DEC_BOX_DEPS) $(SRC)/core/gr_amb.h $(SRC)/core/gr_conv.h $(SRC)/core/gr_wav.h $(call PROPS_O,amb_binaural_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,amb_binaural_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

# Ambisonics sound field tools: rotation, warping and virtual microphones have a compact/expandable UI; format conversion has no graphical interface
$(DIST)/gr.amb.rot~.$(EXT): $(SRC)/objects/amb_rot_tilde.cpp $(CORE) $(SRC)/core/gr_amb.h $(SRC)/core/gr_amb_xform.h $(SRC)/core/gr_props.h $(call PROPS_O,amb_rot_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,amb_rot_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.amb.manipulate~.$(EXT): $(SRC)/objects/amb_manipulate_tilde.cpp $(CORE) $(SRC)/core/gr_amb.h $(SRC)/core/gr_amb_xform.h $(SRC)/core/gr_props.h $(call PROPS_O,amb_manipulate_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,amb_manipulate_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.amb.mic~.$(EXT): $(SRC)/objects/amb_mic_tilde.cpp $(CORE) $(SRC)/core/gr_amb.h $(SRC)/core/gr_amb_xform.h $(SRC)/core/gr_scene.h $(SRC)/core/gr_spk.h $(SRC)/core/gr_props.h $(call PROPS_O,amb_mic_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,amb_mic_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.amb.conv~.$(EXT): $(SRC)/objects/amb_conv_tilde.cpp $(SRC)/core/gr_amb.h $(SRC)/core/gr_amb_xform.h
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

# Ambisonics <-> plain signals (generalized B-format <-> A-format), no graphical interface (GR_PTS_KIND=0 tofx~, 1 fromfx~)
$(DIST)/gr.amb.tofx~.$(EXT): $(SRC)/objects/amb_fx_pts_tilde.cpp $(SRC)/core/gr_amb.h $(SRC)/core/gr_amb_xform.h $(SRC)/core/gr_amb_pts.h
	$(CXX) $(CXXFLAGS) -DGR_PTS_KIND=0 $< -o $@ $(LDFLAGS)

$(DIST)/gr.amb.fromfx~.$(EXT): $(SRC)/objects/amb_fx_pts_tilde.cpp $(SRC)/core/gr_amb.h $(SRC)/core/gr_amb_xform.h $(SRC)/core/gr_amb_pts.h
	$(CXX) $(CXXFLAGS) -DGR_PTS_KIND=1 $< -o $@ $(LDFLAGS)

$(DIST)/gr.spat.pan~.$(EXT): $(SRC)/objects/spat_pan_tilde.cpp $(SPHERE) $(SRC)/core/gr_bass.h $(SRC)/core/gr_ramp.h
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDFLAGS)

$(DIST)/gr.preset.$(EXT): $(SRC)/objects/preset.cpp $(CORE) $(SRC)/core/gr_keymon.h $(SRC)/core/gr_props.h $(call PROPS_O,preset) $(NUMBOX_EXTRA_DEPS)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(NUMBOX_EXTRA_OBJ) $(call PROPS_O,preset) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.toggle.$(EXT) $(DIST)/gr.tgl.$(EXT): $(SRC)/objects/switch.cpp $(CORE) $(SRC)/core/gr_controls.h $(SRC)/core/gr_props.h $(call PROPS_O,switch)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,switch) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.ctl.$(EXT): $(SRC)/objects/ctl.cpp $(CORE) $(SRC)/core/gr_numedit.h $(SRC)/core/gr_dollar.h $(SRC)/core/gr_controls.h $(SRC)/core/gr_handle.h $(SRC)/core/gr_keymon.h $(SRC)/core/gr_props.h $(call PROPS_O,ctl) $(NUMBOX_EXTRA_DEPS)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(NUMBOX_EXTRA_OBJ) $(call PROPS_O,ctl) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.radio.$(EXT): $(SRC)/objects/radio.cpp $(CORE) $(SRC)/core/gr_controls.h $(SRC)/core/gr_props.h $(call PROPS_O,radio)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,radio) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.checkbox.$(EXT): $(SRC)/objects/checkbox.cpp $(CORE) $(SRC)/core/gr_controls.h $(SRC)/core/gr_props.h $(call PROPS_O,checkbox)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,checkbox) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.prop.$(EXT): $(SRC)/objects/prop.cpp $(CORE) $(SRC)/core/gr_numedit.h $(SRC)/core/gr_controls.h $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ) $(SRC)/core/gr_props.h $(call PROPS_O,prop)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,prop) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.button.$(EXT): $(SRC)/objects/button.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,button)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,button) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.knob.$(EXT): $(SRC)/objects/knob.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,knob)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,knob) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.tab.$(EXT): $(SRC)/objects/tab.cpp $(CORE) $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ) $(SRC)/core/gr_props.h $(call PROPS_O,tab)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,tab) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD)

$(DIST)/gr.text.$(EXT): $(SRC)/objects/text.cpp $(CORE) $(SRC)/core/gr_fonts.h $(SRC)/core/gr_balloon.h $(SRC)/core/gr_keymon.h $(SRC)/third_party/stb/stb_truetype.h $(SRC)/core/gr_props.h $(call PROPS_O,text) $(NUMBOX_EXTRA_DEPS)
	$(CXX) $(CXXFLAGS) -I$(SRC)/third_party/stb $(PROPS_FLAGS) $< $(call PROPS_O,text) $(NUMBOX_EXTRA_OBJ) -o $@ $(LDFLAGS) $(PROPS_LD) $(NUMBOX_EXTRA_LD)

$(DIST)/gr.svg.$(EXT): $(SRC)/objects/svg.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,svg)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,svg) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.panel.$(EXT): $(SRC)/objects/panel.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,panel)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,panel) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.config.$(EXT): $(SRC)/objects/gramsci_settings.cpp $(CORE) $(SRC)/third_party/nlohmann/json.hpp $(SRC)/core/gr_props.h $(call PROPS_O,config)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,config) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.amsci.$(EXT): $(SRC)/objects/gramsci_settings.cpp $(CORE) $(SRC)/third_party/nlohmann/json.hpp $(SRC)/core/gr_props.h $(call PROPS_O,amsci)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,amsci) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.piano.$(EXT): $(SRC)/objects/piano.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,piano)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,piano) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.colorpicker.$(EXT): $(SRC)/objects/colorpicker.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,colorpicker)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,colorpicker) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.seq.$(EXT): $(SRC)/objects/seq.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,seq)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,seq) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.mtx_ctl.$(EXT): $(SRC)/objects/mtx_ctl.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,mtx_ctl)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,mtx_ctl) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.spat.speakers.$(EXT): $(SRC)/objects/spat_speakers.cpp $(CORE) $(TRANSPORT) $(PLANE) $(SPHERE) $(SRC)/core/gr_props.h $(call PROPS_O,spat_speakers)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,spat_speakers) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.spat.3d.$(EXT): $(SRC)/objects/spat_3d.cpp $(CORE) $(TRANSPORT) $(PLANE) $(SPHERE) $(SRC)/core/gr_props.h $(call PROPS_O,spat_3d)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,spat_3d) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.spat.phys.$(EXT): $(SRC)/objects/spat_phys.cpp $(CORE) $(PLANE) $(SPHERE) $(SRC)/core/gr_physsim.h $(SRC)/core/gr_props.h $(call PROPS_O,spat_phys)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,spat_phys) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.spat.2d.$(EXT): $(SRC)/objects/pan2d_ctl.cpp $(CORE) $(TRANSPORT) $(PLANE) $(SPHERE) $(SRC)/core/gr_props.h $(call PROPS_O,spat_2d)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,spat_2d) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.pan2d_ctl.$(EXT): $(SRC)/objects/pan2d_ctl.cpp $(CORE) $(TRANSPORT) $(PLANE) $(SPHERE) $(SRC)/core/gr_props.h $(call PROPS_O,pan2d_ctl)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,pan2d_ctl) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.nodes.$(EXT): $(SRC)/objects/nodes.cpp $(CORE) $(TRANSPORT) $(PLANE) $(SRC)/core/gr_props.h $(call PROPS_O,nodes)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,nodes) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.multislider.$(EXT): $(SRC)/objects/multislider.cpp $(CORE) $(TRANSPORT) $(SRC)/core/gr_props.h $(call PROPS_O,multislider)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,multislider) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.filter_ctl.$(EXT): $(SRC)/objects/filter_ctl.cpp $(CORE) $(TRANSPORT) $(SRC)/core/gr_props.h $(call PROPS_O,filter_ctl)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,filter_ctl) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.eq~.$(EXT): $(SRC)/objects/eq_tilde.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,eq_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,eq_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.slider.$(EXT): $(SRC)/objects/slider.cpp $(CORE) $(SRC)/core/gr_props.h $(SRC)/core/gr_handle.h $(call PROPS_O,slider)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,slider) -o $@ $(LDFLAGS) $(PROPS_LD)

# gr.gain~ (alias gr.g~): a gain fader with its own VU, the same source under both names
GAIN_DEPS := $(SRC)/objects/gain_tilde.cpp $(CORE) $(SRC)/core/gr_props.h $(SRC)/core/gr_handle.h
$(DIST)/gr.gain~.$(EXT): $(GAIN_DEPS) $(call PROPS_O,gain_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,gain_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.g~.$(EXT): $(GAIN_DEPS) $(call PROPS_O,g_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,g_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.radar.$(EXT): $(SRC)/objects/radar.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,radar)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,radar) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.ddmenu.$(EXT): $(SRC)/objects/ddmenu.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,ddmenu)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,ddmenu) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.rslider.$(EXT): $(SRC)/objects/rslider.cpp $(CORE) $(SRC)/core/gr_props.h $(SRC)/core/gr_handle.h $(call PROPS_O,rslider)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,rslider) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.vu.$(EXT): $(SRC)/objects/vu.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,vu)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,vu) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.clock.$(EXT): $(SRC)/objects/clock.cpp $(CORE) $(TRANSPORT) $(SRC)/core/gr_keymon.h $(NUMBOX_EXTRA_DEPS) $(SRC)/core/gr_props.h $(call PROPS_O,clock)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,clock) $(NUMBOX_EXTRA_OBJ) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD)

$(DIST)/gr.cue.$(EXT): $(SRC)/objects/cue.cpp $(SRC)/core/gr_cue_core.h $(CORE) $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ) $(SRC)/core/gr_props.h $(call PROPS_O,cue)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,cue) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD)

$(DIST)/gr.numbox.$(EXT) $(DIST)/gr.f.$(EXT): $(SRC)/objects/numbox.cpp $(CORE) $(SRC)/core/gr_numedit.h $(SRC)/core/gr_keymon.h $(NUMBOX_EXTRA_DEPS) $(SRC)/core/gr_props.h $(call PROPS_O,numbox)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,numbox) $(NUMBOX_EXTRA_OBJ) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD)

$(DIST)/gr.message.$(EXT) $(DIST)/gr.m.$(EXT): $(SRC)/objects/m.cpp $(CORE) $(SRC)/core/gr_dollar.h $(SRC)/core/gr_keymon.h $(SRC)/core/gr_textedit.h $(NUMBOX_EXTRA_DEPS) $(SRC)/core/gr_props.h $(call PROPS_O,m)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,m) $(NUMBOX_EXTRA_OBJ) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD)

$(DIST)/gr.list.$(EXT) $(DIST)/gr.l.$(EXT): $(SRC)/objects/list.cpp $(CORE) $(SRC)/core/gr_keymon.h $(SRC)/core/gr_textedit.h $(NUMBOX_EXTRA_DEPS) $(SRC)/core/gr_props.h $(call PROPS_O,list)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,list) $(NUMBOX_EXTRA_OBJ) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD)

$(DIST)/gr.play_ctl.$(EXT): $(SRC)/objects/play_ctl.cpp $(CORE) $(TRANSPORT) $(SRC)/core/gr_props.h $(call PROPS_O,play_ctl)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,play_ctl) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.rec_ctl.$(EXT): $(SRC)/objects/rec_ctl.cpp $(CORE) $(TRANSPORT) $(SRC)/core/gr_props.h $(call PROPS_O,rec_ctl)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,rec_ctl) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.soundview~.$(EXT): $(SRC)/objects/soundview.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,soundview)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,soundview) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.sonogram~.$(EXT): $(SRC)/objects/sonogram.cpp $(CORE) $(SRC)/core/plugdata_gpu.hpp $(SRC)/core/plugdata_image.hpp $(SRC)/core/plugdata_image_win.hpp $(SRC)/core/plugdata_image_sys_linux.hpp $(SRC)/core/gr_props.h $(call PROPS_O,sonogram)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,sonogram) -o $@ $(LDFLAGS) $(PROPS_LD)

BUFFER_H := $(SRC)/core/gr_buffer.h $(SRC)/core/gr_wavwrite.h

VORBIS_SRCS := $(wildcard $(SRC)/third_party/vorbis/src/*.c) $(SRC)/third_party/stb/stb_vorbis.c
VORBIS_OBJS := $(patsubst $(SRC)/%.c,$(OBJDIR)/vorbis/%.o,$(VORBIS_SRCS))

$(OBJDIR)/vorbis/%.o: $(SRC)/%.c
	@mkdir -p $(@D)
	$(CXX) -x c -O3 -fPIC -w -I$(SRC)/third_party/vorbis/include -I$(SRC)/third_party/vorbis/src $(ARCHFLAGS) $(if $(filter 1,$(STRIP_DEBUG)),-ffunction-sections -fdata-sections) -c $< -o $@

$(DIST)/gr.buf~.$(EXT): $(SRC)/objects/buf_tilde.cpp $(CORE) $(TRANSPORT) $(BUFFER_H) $(SRC)/core/gr_adm.h $(SRC)/core/gr_audiofile.h $(SRC)/core/gr_wavwrite.h $(SRC)/core/gr_poly_player.h $(SRC)/core/gr_props.h $(call PROPS_O,buf_tilde) $(VORBIS_OBJS)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,buf_tilde) $(VORBIS_OBJS) -o $@ $(AUDIO_LDFLAGS) $(PROPS_LD)

$(DIST)/gr.play~.$(EXT): $(SRC)/objects/play_tilde.cpp $(CORE) $(TRANSPORT) $(BUFFER_H) $(SRC)/core/gr_props.h $(call PROPS_O,play_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,play_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.diskrec~.$(EXT): $(SRC)/objects/diskrec_tilde.cpp $(CORE) $(TRANSPORT) $(SRC)/core/gr_audio_hw.h $(SRC)/core/gr_adm.h $(SRC)/core/gr_wavwrite.h $(SRC)/core/gr_props.h $(call PROPS_O,diskrec_tilde) $(VORBIS_OBJS)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,diskrec_tilde) $(VORBIS_OBJS) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.rec~.$(EXT): $(SRC)/objects/rec_tilde.cpp $(CORE) $(TRANSPORT) $(BUFFER_H) $(SRC)/core/gr_adm.h $(SRC)/core/gr_wavwrite.h $(SRC)/core/gr_props.h $(call PROPS_O,rec_tilde) $(VORBIS_OBJS)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,rec_tilde) $(VORBIS_OBJS) -o $@ $(LDFLAGS) $(PROPS_LD)

# granular synthesis from a buffer: the same source, with GR_SPAT_GRAIN for the spatial one
GRAIN_DEPS := $(SRC)/objects/bufgrain_tilde.cpp $(CORE) $(SRC)/core/gr_grain.h $(SRC)/core/gr_props.h
$(DIST)/gr.bufgrain~.$(EXT): $(GRAIN_DEPS) $(call PROPS_O,bufgrain_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,bufgrain_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.amb.bufgrain~.$(EXT): $(GRAIN_DEPS) $(PLANE) $(SPHERE) $(SRC)/core/gr_spk_engine.h $(call PROPS_O,amb_bufgrain_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) -DGR_SPAT_GRAIN $< $(call PROPS_O,amb_bufgrain_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

# gr.sustain~ and gr.amb.sustain~: hold a region of a buffer (the same source, with GR_SUSTAIN_AMB)
SUSTAIN_DEPS := $(SRC)/objects/sustain_tilde.cpp $(CORE) $(SRC)/core/gr_sustain.h $(SRC)/core/gr_grain.h $(SRC)/core/gr_pitch.h $(SRC)/core/gr_conv.h $(SRC)/core/gr_buffer.h $(SRC)/core/gr_amb.h $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ)
$(DIST)/gr.sustain~.$(EXT): $(SUSTAIN_DEPS) $(call PROPS_O,sustain_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,sustain_tilde) $(AGENT_KEY_OBJ) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.amb.sustain~.$(EXT): $(SUSTAIN_DEPS) $(SRC)/core/gr_amb.h $(SRC)/core/gr_ordbadge.h $(call PROPS_O,amb_sustain_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) -DGR_SUSTAIN_AMB $< $(call PROPS_O,amb_sustain_tilde) $(AGENT_KEY_OBJ) -o $@ $(LDFLAGS) $(PROPS_LD)


# gr.spec.partials.delay~ and gr.amb.spec.partials.delay~: spectral peaks (FFT or CQT) delayed & scattered in time and space
SPECSCATTER_DEPS := $(SRC)/objects/spec_scatter_tilde.cpp $(CORE) $(SRC)/core/gr_specscatter.h $(SRC)/core/gr_amb.h $(SRC)/core/gr_conv.h $(SRC)/core/gr_grain.h $(SRC)/core/gr_ordbadge.h
TARGETS += $(DIST)/gr.spec.partials.delay~.$(EXT) $(DIST)/gr.amb.spec.partials.delay~.$(EXT)
$(DIST)/gr.spec.partials.delay~.$(EXT): $(SPECSCATTER_DEPS) $(call PROPS_O,spec_scatter_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,spec_scatter_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)
$(DIST)/gr.amb.spec.partials.delay~.$(EXT): $(SPECSCATTER_DEPS) $(call PROPS_O,amb_spec_scatter_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) -DGR_SPECSCATTER_AMB $< $(call PROPS_O,amb_spec_scatter_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

# OSC family: the same hub (gr_osc_hub.h) and the codec (gr_osc.h); each object is its own binary
OSC_DEPS := $(CORE) $(SRC)/core/gr_osc.h $(SRC)/core/gr_net.h $(SRC)/core/gr_osc_hub.h $(SRC)/core/gr_props.h
$(DIST)/gr.osc.send.$(EXT): $(SRC)/objects/osc_send.cpp $(SRC)/core/gr_oscui.h $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ) $(OSC_DEPS) $(call PROPS_O,osc_send)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,osc_send) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD) $(OSC_LD)
$(DIST)/gr.osc.receive.$(EXT): $(SRC)/objects/osc_receive.cpp $(SRC)/core/gr_oscui.h $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ) $(OSC_DEPS) $(call PROPS_O,osc_receive)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,osc_receive) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD) $(OSC_LD)
$(DIST)/gr.osc.route.$(EXT): $(SRC)/objects/osc_route.cpp $(SRC)/core/gr_oscui.h $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ) $(OSC_DEPS) $(call PROPS_O,osc_route)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,osc_route) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD) $(OSC_LD)
$(DIST)/gr.osc.monitor.$(EXT): $(SRC)/objects/osc_monitor.cpp $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ) $(OSC_DEPS) $(call PROPS_O,osc_monitor)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(AGENT_KEY_OBJ) $(call PROPS_O,osc_monitor) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD) $(OSC_LD)

$(DIST)/gr.osc.control.$(EXT): $(SRC)/objects/osc_control.cpp $(SRC)/core/gr_scope.h $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,osc_control)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,osc_control) -o $@ $(LDFLAGS) $(PROPS_LD)
$(DIST)/gr.net.server.$(EXT): $(SRC)/objects/server.cpp $(CORE) $(SRC)/core/gr_props.h $(SRC)/third_party/nlohmann/json.hpp $(call PROPS_O,server)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,server) -o $@ $(LDFLAGS) $(PROPS_LD) $(OSC_LD)
ifneq ($(SERVER_HOST),)
ifeq ($(PLATFORM),windows)
# Windows: the helper talks to Pd through a local socket (--ctl), not through stdin and stdout
$(SERVER_HOST): $(SRC)/server/gr_server_host.cpp $(SRC)/third_party/nlohmann/json.hpp
	$(CXX) -std=c++17 -O2 -Wall -Wextra $(WIN_HOST_STRIP_FLAGS) $< -o $@ -static -static-libgcc -static-libstdc++ -lws2_32 -liphlpapi -lbcrypt
else
$(SERVER_HOST): $(SRC)/server/gr_server_host.cpp $(SRC)/third_party/nlohmann/json.hpp
	$(CXX) -std=c++17 -O2 -Wall -Wextra $(HOST_ARCHFLAGS) $< -o $@ -lpthread
endif
endif

$(DIST)/gr.amb.fdnreverb~.$(EXT): $(SRC)/objects/fdn_reverb_tilde.cpp $(CORE) $(SRC)/core/gr_fdn.h $(SRC)/core/gr_amb.h $(SRC)/core/gr_props.h $(call PROPS_O,fdn_reverb_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,fdn_reverb_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

# gr.bus~, gr.mco~ and gr.mci~: unified multichannel router/mixer (GR_BUS_KIND=0|1|2)
$(DIST)/gr.bus~.$(EXT): $(SRC)/objects/bus_tilde.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,bus_tilde)
	$(CXX) $(CXXFLAGS) -DGR_BUS_KIND=0 $(PROPS_FLAGS) $< $(call PROPS_O,bus_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.mco~.$(EXT): $(SRC)/objects/bus_tilde.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,mco_tilde)
	$(CXX) $(CXXFLAGS) -DGR_BUS_KIND=1 $(PROPS_FLAGS) $< $(call PROPS_O,mco_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

# gr.shift~: pitch shifter (engines in core/gr_pitch.h)
$(DIST)/gr.shift~.$(EXT): $(SRC)/objects/pitch_tilde.cpp $(CORE) $(SRC)/core/gr_props.h $(SRC)/core/gr_pitch.h $(SRC)/core/gr_conv.h $(call PROPS_O,shift_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,shift_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.mci~.$(EXT): $(SRC)/objects/bus_tilde.cpp $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,mci_tilde)
	$(CXX) $(CXXFLAGS) -DGR_BUS_KIND=2 $(PROPS_FLAGS) $< $(call PROPS_O,mci_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

# gr.adc~ and gr.dac~: the same source, with GR_DAC for the second
$(DIST)/gr.adc~.$(EXT): $(SRC)/objects/audio_io.cpp $(CORE) $(SRC)/core/gr_audio_hw.h $(SRC)/core/gr_props.h $(call PROPS_O,adc_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,adc_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.dac~.$(EXT): $(SRC)/objects/audio_io.cpp $(CORE) $(SRC)/core/gr_audio_hw.h $(SRC)/core/gr_props.h $(call PROPS_O,dac_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) -DGR_DAC $< $(call PROPS_O,dac_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.patchbay~.$(EXT): $(SRC)/objects/patchbay_tilde.cpp $(CORE) $(SRC)/core/gr_patchgrid.h $(SRC)/core/gr_props.h $(call PROPS_O,patchbay_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,patchbay_tilde) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.playlist~.$(EXT): $(SRC)/objects/playlist_tilde.cpp $(CORE) $(SRC)/core/gr_audiofile.h $(SRC)/core/gr_poly_player.h $(SRC)/core/gr_props.h $(call PROPS_O,playlist_tilde) $(VORBIS_OBJS)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,playlist_tilde) $(VORBIS_OBJS) -o $@ $(AUDIO_LDFLAGS) $(PROPS_LD)

$(DIST)/gr.agent.$(EXT): $(SRC)/objects/agent.cpp $(SRC)/agent/agent_protocol.h $(SRC)/agent/agent_process.h $(SRC)/core/gr_balloon.h $(SRC)/core/gr_connections.h $(SRC)/core/gr_keymon.h $(AGENT_KEY_OBJ) $(OBJDIR)/agent_process.o $(CORE) $(SRC)/core/gr_props.h $(call PROPS_O,agent)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $(AGENT_KEY_FLAGS) $< $(OBJDIR)/agent_process.o $(AGENT_KEY_OBJ) $(call PROPS_O,agent) -o $@ $(LDFLAGS) $(NUMBOX_EXTRA_LD) $(PROPS_LD) $(AGENT_LD)

$(OBJDIR)/gr_keymon_win.o: $(SRC)/core/gr_keymon_win.cpp $(SRC)/core/gr_keymon.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/agent_process.o: $(SRC)/agent/agent_process.cpp $(SRC)/agent/agent_process.h $(SRC)/agent/agent_win.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(DIST)/gr_agent/%: $(SRC)/agent/%
	@mkdir -p $(dir $@)
	cp $< $@

AGENT_HEADERS := $(addprefix $(SRC)/agent/,agent_app.h agent_backends.h agent_bench.h agent_catalog.h ../core/gr_balloon.h agent_fix.h agent_image.h agent_os.h agent_patch.h agent_protocol.h agent_run.h agent_security.h) $(SRC)/third_party/nlohmann/json.hpp
$(DIST)/gr_agent_host: $(SRC)/agent/agent_host_mac.mm $(AGENT_HEADERS)
	$(CXX) -std=c++17 -O2 -fobjc-arc -Wall -Wextra $(HOST_ARCHFLAGS) $< -o $@ -framework Cocoa -framework WebKit $(MAC_HOST_STRIP_FLAGS)

ifeq ($(PLATFORM),linux)
# agent (Linux): WebKitGTK window
$(DIST)/gr_agent_host.l_$(ARCH): $(SRC)/agent/agent_host_gtk.cpp $(AGENT_HEADERS)
	$(CXX) -std=c++17 -O2 -Wall -Wextra $(LINUX_HOST_STRIP_FLAGS) -I$(SRC)/third_party $(shell $(PKG_CONFIG) --cflags $(WEBKITGTK)) $< -o $@ $(shell $(PKG_CONFIG) --libs $(WEBKITGTK)) -lpthread

# webview (Linux): WebKitGTK helper process
$(DIST)/webview_host.l_$(ARCH): $(SRC)/webview/webview_host_gtk.cpp $(SRC)/webview/webview_shm.h $(SRC)/webview/gr_params.h
	$(CXX) -std=c++17 -O2 -Wall -Wextra $(LINUX_HOST_STRIP_FLAGS) -I$(SRC)/webview $(shell $(PKG_CONFIG) --cflags $(WEBKITGTK)) $< -o $@ $(shell $(PKG_CONFIG) --libs $(WEBKITGTK))
else
# webview (macOS): WKWebView helper process
$(DIST)/webview_host: $(SRC)/webview/webview_host.mm $(SRC)/webview/webview_shm.h $(SRC)/webview/gr_params.h $(SRC)/webview/gr_audio_tap.h
	$(CXX) -std=c++17 -O3 -fobjc-arc -Wall -Wextra $(HOST_ARCHFLAGS) $< -o $@ -framework Cocoa -framework WebKit $(MAC_HOST_STRIP_FLAGS)
endif

$(DIST)/gr_agent_host.exe: $(SRC)/agent/agent_host_win.cpp $(SRC)/agent/agent_win.h $(AGENT_HEADERS)
	$(CXX) -std=c++17 -O2 -Wall -Wextra $(WIN_HOST_STRIP_FLAGS) -I$(WEBVIEW2_DIR) $< -o $@ -mwindows -static -static-libgcc -static-libstdc++ -lole32 -loleaut32 -lshlwapi -lshell32 -luuid -luser32 -lgdi32

# webview (Windows): WebView2 host (plain COM, no WinRT) and the loader next to it
$(DIST)/webview_host.exe: $(SRC)/webview/webview_host_win.cpp $(SRC)/webview/webview_shm.h $(SRC)/webview/gr_params.h
	$(CXX) -std=c++17 -O2 -Wall -Wextra $(WIN_HOST_STRIP_FLAGS) -I$(SRC)/webview -I$(WEBVIEW2_DIR) $< -o $@ -static -static-libgcc -static-libstdc++ -lole32 -loleaut32 -lshlwapi -lshell32 -lwindowscodecs -luuid -lgdi32 -luser32

$(DIST)/WebView2Loader.dll: $(WEBVIEW2_DIR)/WebView2Loader.dll
	cp $< $@

$(DIST)/gr.webview.$(EXT): $(SRC)/objects/webview.cpp $(CORE) $(SRC)/webview/webview_shm.h $(SRC)/core/plugdata_gpu.hpp $(SRC)/core/plugdata_image.hpp $(SRC)/core/plugdata_image_win.hpp $(SRC)/core/plugdata_image_sys_linux.hpp $(WEBVIEW_HOST) $(SRC)/core/gr_props.h $(call PROPS_O,webview)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(call PROPS_O,webview) -o $@ $(LDFLAGS) $(PROPS_LD)

$(DIST)/gr.movie~.$(EXT): $(SRC)/objects/movie_tilde.cpp $(CORE) $(SRC)/core/gr_movie.h $(MOVIE_OBJ) $(SRC)/core/plugdata_gpu.hpp $(SRC)/core/plugdata_image.hpp $(SRC)/core/plugdata_image_win.hpp $(SRC)/core/plugdata_image_sys_linux.hpp $(SRC)/core/gr_props.h $(call PROPS_O,movie_tilde)
	$(CXX) $(CXXFLAGS) $(PROPS_FLAGS) $< $(MOVIE_OBJ) $(call PROPS_O,movie_tilde) -o $@ $(LDFLAGS) $(MOVIE_LD) $(PROPS_LD)

$(OBJDIR)/gr_movie_mac.o: $(SRC)/core/gr_movie_mac.mm $(SRC)/core/gr_movie.h
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O3 -fPIC -fobjc-arc -Wall -Wextra $(ARCHFLAGS) -I$(SRC)/core -c $< -o $@

$(OBJDIR)/gr_movie_linux.o: $(SRC)/core/gr_movie_linux.cpp $(SRC)/core/gr_movie.h
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O3 -fPIC -Wall -Wextra -I$(SRC)/core $(MOVIE_CFLAGS) -c $< -o $@

$(OBJDIR)/gr_movie_win.o: $(SRC)/core/gr_movie_win.cpp $(SRC)/core/gr_movie.h
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O3 -Wall -Wextra -I$(SRC)/core -c $< -o $@

.SECONDARY:

$(OBJDIR)/gr_props_%.o: $(SRC)/core/gr_props_mac.mm $(SRC)/core/gr_props.h
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O3 -fPIC -fobjc-arc -Wall -Wextra $(ARCHFLAGS) -I$(SRC)/core -DGR_PROPS_SUFFIX=$* -c $< -o $@

$(OBJDIR)/gr_keymon_mac.o: $(SRC)/core/gr_keymon_mac.mm $(SRC)/core/gr_keymon.h
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O3 -fPIC -fobjc-arc -Wall -Wextra $(ARCHFLAGS) -I$(SRC)/core -c $< -o $@

# only the files of the target platform (the folder may hold the others), plus the old extensions
clean:
	rm -rf $(OBJDIR)
	rm -f $(DIST)/gr.*.$(EXT) $(DIST)/gr.*.$(LEGACY_EXT) $(CLEAN_EXTRA)

.PHONY: all clean

all: $(TARGETS) $(EXTRA_TARGETS)
