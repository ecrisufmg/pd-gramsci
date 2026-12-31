/**
 * @file webview_host.mm
 * @brief Out-of-process macOS WKWebView renderer & JS bridge for [webview]
 *
 * Runs WebKit (WKWebView) in a dedicated helper process so web page loading,
 * DOM layout, WebGL, and p5.js / Canvas2D animations never touch Pure Data's
 * real-time audio thread. Frames are published through a shared-memory file
 * (see webview_shm.h).
 */

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
#include "gr_audio_tap.h"
#include "gr_params.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include "webview_shm.h"

// Usage: webview_host <width> <height> <shm_path> <fps> [<signal channels in> <signal channels out>]

static int gAudioIn = 0, gAudioOut = 0;            // @in, @out
static WebViewAudioRing* gRingOut = nullptr;       // page to Pure Data
static WebViewAudioRing* gRingIn = nullptr;        // Pure Data to page

@interface PxWebViewBridge : NSObject <WKNavigationDelegate, WKUIDelegate, WKScriptMessageHandler, NSWindowDelegate>
@property (nonatomic, strong) NSWindow* window;
@property (nonatomic, strong) WKWebView* webView;
@property (nonatomic, strong) WKWebViewConfiguration* sharedCfg;
@property (nonatomic, strong) NSWindow* extWindow;
@property (nonatomic, strong) WKWebView* extWebView;
@property (nonatomic, copy) NSString* lastHtml;
@property (nonatomic, copy) NSString* lastUrl;
@property (nonatomic, copy) NSString* lastFile;
@property (nonatomic, assign) BOOL popoutActive;
@property (nonatomic, assign) BOOL syncPopout;
@property (nonatomic, assign) int viewWidth;
@property (nonatomic, assign) int viewHeight;
@property (nonatomic, assign) BOOL snapshotInFlight;
@property (nonatomic, strong) NSTimer* timer;
@end

@implementation PxWebViewBridge

static WebViewShmHeader* gShm = nullptr;
static uint64_t gLastHash = 0;
static uint32_t gLastW = 0, gLastH = 0;
static int gOutW = 0, gOutH = 0; // output size of the pixels (0 = same as the page)
static bool gHaveFrame = false;
static std::chrono::steady_clock::time_point gLastPublish;

static int clampDim(int v, int hi) { return std::min(std::max(32, v), hi); }

- (instancetype)initWithWidth:(int)w height:(int)h {
    self = [super init];
    if (self) {
        _viewWidth = clampDim(w, (int)GRAMSCI_WEBVIEW_MAX_W);
        _viewHeight = clampDim(h, (int)GRAMSCI_WEBVIEW_MAX_H);
        _snapshotInFlight = NO;

        WKWebViewConfiguration* cfg = [[WKWebViewConfiguration alloc] init];
        WKUserContentController* ucc = [[WKUserContentController alloc] init];

        // Inject window.pd and window.max bidirectional bridge
        NSString* bridgeJS =
            @"window.pd = {\n"
             "  _handlers: [],\n"
             "  send: function() {\n"
             "    var args = Array.prototype.slice.call(arguments);\n"
             "    window.webkit.messageHandlers.pd.postMessage({type: 'outlet', args: args});\n"
             "  },\n"
             "  outlet: function() {\n"
             "    var args = Array.prototype.slice.call(arguments);\n"
             "    window.webkit.messageHandlers.pd.postMessage({type: 'outlet', args: args});\n"
             "  },\n"
             "  onMessage: function(fn) { this._handlers.push(fn); },\n"
             "  _dispatch: function(sel, args) {\n"
             "    for (var i = 0; i < this._handlers.length; i++) {\n"
             "      try { this._handlers[i].apply(null, [sel].concat(args)); } catch(e) {}\n"
             "    }\n"
             "    if (window.max && window.max._inlets && window.max._inlets[sel]) {\n"
             "      try { window.max._inlets[sel].apply(null, args); } catch(e) {}\n"
             "    }\n"
             "  },\n"
             "  _synthMouse: function(type, x, y, buttons, mods) {\n"
             "    var el = document.elementFromPoint(x, y) || document.body || document.documentElement;\n"
             "    if (!el) return;\n"
             "    var m = mods || 0;\n"
             "    var opts = {bubbles: true, cancelable: true, clientX: x, clientY: y, screenX: x, screenY: y, button: 0, buttons: buttons, shiftKey: !!(m & 1), altKey: !!(m & 2)};\n"
             "    try { el.dispatchEvent(new PointerEvent(type.replace('mouse', 'pointer'), opts)); } catch(e) {}\n"
             "    try { el.dispatchEvent(new MouseEvent(type, opts)); } catch(e) {}\n"
             "    if (type === 'mousedown') {\n"
             "      if (el.focus) el.focus();\n"
             "    } else if (type === 'mouseup') {\n"
             "      try { el.dispatchEvent(new MouseEvent('click', opts)); } catch(e) {}\n"
             "    }\n"
             "  }\n"
             "};\n"
             "window.max = {\n"
             "  _inlets: {},\n"
             "  outlet: function() {\n"
             "    var args = Array.prototype.slice.call(arguments);\n"
             "    window.webkit.messageHandlers.pd.postMessage({type: 'outlet', args: args});\n"
             "  },\n"
             "  bindInlet: function(name, fn) { this._inlets[name] = fn; }\n"
             "};\n";
        bridgeJS = [bridgeJS stringByAppendingString:[NSString stringWithUTF8String:GR_PARAMS_JS]];

        WKUserScript* script = [[WKUserScript alloc] initWithSource:bridgeJS
                                                      injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                   forMainFrameOnly:NO];
        [ucc addUserScript:script];
        if (gAudioIn > 0 || gAudioOut > 0) {
            NSString* conf = [NSString stringWithFormat:@"window.__grAudio = {in: %d, out: %d};", gAudioIn, gAudioOut];
            [ucc addUserScript:[[WKUserScript alloc] initWithSource:conf
                                                      injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                   forMainFrameOnly:NO]];
            [ucc addUserScript:[[WKUserScript alloc] initWithSource:[NSString stringWithUTF8String:GR_AUDIO_TAP_JS]
                                                      injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                   forMainFrameOnly:NO]];
            cfg.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
        }
        [ucc addScriptMessageHandler:self name:@"pd"];
        cfg.userContentController = ucc;
        _sharedCfg = cfg;

        NSRect rect = NSMakeRect(0, 0, _viewWidth, _viewHeight);
        // The window must be *on screen* (nearly transparent, click-through, desktop level):
        // an off-screen/occluded window makes WebKit report visibilityState=hidden and
        // pause requestAnimationFrame, which freezes p5.js / canvas animations.
        _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, _viewWidth, _viewHeight)
                                              styleMask:NSWindowStyleMaskBorderless
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
        [_window setReleasedWhenClosed:NO];
        [_window setOpaque:NO];
        [_window setBackgroundColor:[NSColor clearColor]];
        [_window setAlphaValue:0.01];
        [_window setIgnoresMouseEvents:YES];
        [_window setHasShadow:NO];
        [_window setLevel:kCGDesktopWindowLevel];
        [_window setCollectionBehavior:NSWindowCollectionBehaviorCanJoinAllSpaces |
                                       NSWindowCollectionBehaviorStationary |
                                       NSWindowCollectionBehaviorIgnoresCycle |
                                       NSWindowCollectionBehaviorTransient];
        [_window orderFrontRegardless];

        _webView = [[WKWebView alloc] initWithFrame:rect configuration:cfg];
        _webView.navigationDelegate = self;
        _webView.UIDelegate = self;
        [_window setContentView:_webView];
    }
    return self;
}

- (void)userContentController:(WKUserContentController*)userContentController
      didReceiveScriptMessage:(WKScriptMessage*)message {
    (void)userContentController;
    if (![message.body isKindOfClass:[NSDictionary class]]) return;
    NSDictionary* dict = (NSDictionary*)message.body;
    NSString* type = dict[@"type"];
    if ([type isEqualToString:@"audio"]) {
        [self writeAudio:dict];
    } else if ([type isEqualToString:@"outlet"]) {
        NSArray* args = dict[@"args"];
        if ([args isKindOfClass:[NSArray class]] && args.count > 0) {
            std::ostringstream oss;
            oss.precision(10);
            oss << "OUTLET";
            for (id item in args) {
                if ([item isKindOfClass:[NSNumber class]]) {
                    oss << " F:" << [item doubleValue];
                } else if ([item isKindOfClass:[NSString class]]) {
                    NSString* s = [(NSString*)item stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
                    s = [s stringByReplacingOccurrencesOfString:@" " withString:@"_"];
                    oss << " S:" << [s UTF8String];
                }
            }
            oss << "\n";
            std::fwrite(oss.str().data(), 1, oss.str().size(), stdout);
            std::fflush(stdout);
        }
    }
}

// One block of interleaved stereo floats from a page. Only one source at a time is written: the first to
// play, until it has been quiet for half a second.
- (void)writeAudio:(NSDictionary*)dict {
    static NSString* source = nil;
    static std::chrono::steady_clock::time_point last;
    NSString* ident = dict[@"id"];
    NSString* b64 = dict[@"data"];
    NSNumber* rate = dict[@"rate"];
    if (!gRingOut || gAudioOut <= 0 || ![ident isKindOfClass:[NSString class]] || ![b64 isKindOfClass:[NSString class]] ||
        ![rate isKindOfClass:[NSNumber class]]) return;
    const auto now = std::chrono::steady_clock::now();
    if (source && ![source isEqualToString:ident] && now - last < std::chrono::milliseconds(500)) return;
    source = ident;
    last = now;
    NSData* data = [[NSData alloc] initWithBase64EncodedString:b64 options:0];
    const size_t ch = static_cast<size_t>(gAudioOut);
    const size_t frames = data.length / (ch * sizeof(float));
    if (frames == 0 || frames > GRAMSCI_WEBVIEW_AUDIO_FRAMES) return;
    const float* in = static_cast<const float*>(data.bytes);
    const uint64_t w = gRingOut->written.load(std::memory_order_relaxed);
    for (size_t i = 0; i < frames; ++i) {
        const size_t at = ((w + i) & (GRAMSCI_WEBVIEW_AUDIO_FRAMES - 1)) * ch;
        std::memcpy(&gRingOut->data[at], in + i * ch, ch * sizeof(float));
    }
    gRingOut->channels.store(static_cast<uint32_t>(ch), std::memory_order_relaxed);
    gRingOut->rate.store(static_cast<uint32_t>(rate.doubleValue), std::memory_order_relaxed);
    gRingOut->written.store(w + frames, std::memory_order_release);
}

// Hands the frames Pure Data wrote since the last call to the page.
- (void)pumpAudioIn {
    static uint64_t readPos = 0;
    const size_t ch = static_cast<size_t>(gAudioIn);
    const uint64_t written = gRingIn->written.load(std::memory_order_acquire);
    const uint32_t rate = gRingIn->rate.load(std::memory_order_relaxed);
    if (!rate || gRingIn->channels.load(std::memory_order_relaxed) != ch) return;
    if (written < readPos || written - readPos > GRAMSCI_WEBVIEW_AUDIO_FRAMES / 2) readPos = written;
    const size_t frames = static_cast<size_t>(written - readPos);
    if (!frames) return;
    NSMutableData* data = [NSMutableData dataWithLength:frames * ch * sizeof(float)];
    float* out = static_cast<float*>(data.mutableBytes);
    for (size_t i = 0; i < frames; ++i) {
        const size_t at = ((readPos + i) & (GRAMSCI_WEBVIEW_AUDIO_FRAMES - 1)) * ch;
        std::memcpy(out + i * ch, &gRingIn->data[at], ch * sizeof(float));
    }
    readPos = written;
    NSString* js = [NSString stringWithFormat:@"window.__grAudioIn && window.__grAudioIn('%@', %u)",
                                              [data base64EncodedStringWithOptions:0], rate];
    [_webView evaluateJavaScript:js completionHandler:nil];
}

- (void)webView:(WKWebView*)webView didFinishNavigation:(WKNavigation*)navigation {
    (void)navigation;
    NSString* urlStr = webView.URL.absoluteString ?: @"";
    std::fprintf(stdout, "URL %s\n", [urlStr UTF8String]);
    std::fflush(stdout);
    // webView.title may still be empty at this point: ask the document
    [webView evaluateJavaScript:@"document.title" completionHandler:^(id result, NSError*) {
        NSString* title = [result isKindOfClass:[NSString class]] ? (NSString*)result : @"";
        title = [title stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
        std::fprintf(stdout, "TITLE %s\n", [title UTF8String]);
        std::fflush(stdout);
    }];
}

- (void)captureFrame {
    if (_snapshotInFlight || !_webView || !gShm) return;
    if (_popoutActive && !_syncPopout) return;

    // Back pressure: the external has not consumed the last published frame yet.
    uint32_t curSeq = gShm->seq.load(std::memory_order_relaxed);
    uint32_t ackSeq = gShm->ack_seq.load(std::memory_order_acquire);
    if (curSeq != ackSeq) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - gLastPublish).count();
        if (ms < 250) return;
    }

    _snapshotInFlight = YES;
    const int snapW = gOutW > 0 ? gOutW : _viewWidth;
    const int snapH = gOutH > 0 ? gOutH : _viewHeight;
    WKSnapshotConfiguration* snapCfg = [[WKSnapshotConfiguration alloc] init];
    const BOOL liveExt = (_popoutActive && _syncPopout);
    snapCfg.rect = liveExt ? _webView.bounds : NSMakeRect(0, 0, _viewWidth, _viewHeight);
    // Captures at the page size and enlarges while drawing (GRAMSCI_WEBVIEW_SNAPSCALE=2 captures at the output size)
    static const bool snapNative = [] { const char* e = getenv("GRAMSCI_WEBVIEW_SNAPSCALE"); return !(e && e[0] == '2'); }();
    snapCfg.snapshotWidth = @(liveExt ? snapW : (snapNative ? _viewWidth : snapW));

    [_webView takeSnapshotWithConfiguration:snapCfg
                          completionHandler:^(NSImage* image, NSError* error) {
        self.snapshotInFlight = NO;
        if (error || !image) return;
        CGImageRef cg = [image CGImageForProposedRect:NULL context:nil hints:nil];
        if (!cg) return;

        uint32_t slot = 1 - (gShm->active_slot & 1);
        uint8_t* px = webviewShmPixels(gShm, slot);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(px, snapW, snapH, 8, (size_t)snapW * 4, cs,
                                                 kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGColorSpaceRelease(cs);
        if (!ctx) return;
        CGContextSetInterpolationQuality(ctx, kCGInterpolationMedium);
        CGContextSetBlendMode(ctx, kCGBlendModeCopy);
        CGContextDrawImage(ctx, CGRectMake(0, 0, snapW, snapH), cg);
        CGContextRelease(ctx);

        uint64_t h64 = webviewHashPixels(px, (size_t)snapW * snapH * 4);
        if (gHaveFrame && h64 == gLastHash && (uint32_t)snapW == gLastW && (uint32_t)snapH == gLastH)
            return; // identical frame: nothing to publish

        gHaveFrame = true;
        gLastHash = h64;
        gLastW = (uint32_t)snapW;
        gLastH = (uint32_t)snapH;
        gShm->width = (uint32_t)snapW;
        gShm->height = (uint32_t)snapH;
        gShm->stride = (uint32_t)snapW * 4;
        gShm->active_slot = slot;
        gShm->frame_hash = h64;
        gLastPublish = std::chrono::steady_clock::now();
        gShm->seq.store(gShm->seq.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }];
}

- (void)startCaptureWithFps:(double)fps {
    [_timer invalidate];
    __weak PxWebViewBridge* weakSelf = self;
    _timer = [NSTimer scheduledTimerWithTimeInterval:(1.0 / std::max(2.0, fps))
                                             repeats:YES
                                               block:^(NSTimer*) {
        [weakSelf captureFrame];
    }];
}

- (void)webView:(WKWebView*)webView runOpenPanelWithParameters:(WKOpenPanelParameters*)parameters
                                           initiatedByFrame:(WKFrameInfo*)frame
                                          completionHandler:(void (^)(NSArray<NSURL*>* _Nullable URLs))completionHandler {
    (void)webView; (void)frame;
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.canChooseFiles = YES;
    panel.canChooseDirectories = parameters.allowsDirectories;
    panel.allowsMultipleSelection = parameters.allowsMultipleSelection;
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp activateIgnoringOtherApps:YES];
    [panel beginWithCompletionHandler:^(NSModalResponse result) {
        if (!_popoutActive) [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        completionHandler(result == NSModalResponseOK ? panel.URLs : nil);
    }];
}

- (void)toggleExtFullscreen:(id)sender {
    (void)sender;
    if (_extWindow) [_extWindow toggleFullScreen:nil];
}

- (void)restoreWebViewToPatch {
    _popoutActive = NO;
    if (_webView && [_window contentView] != _webView) {
        [_webView setFrame:NSMakeRect(0, 0, _viewWidth, _viewHeight)];
        _webView.autoresizingMask = NSViewNotSizable;
        [_window setContentView:_webView];
    }
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
}

- (void)windowWillClose:(NSNotification*)notification {
    if (notification.object == _extWindow) {
        [_extWindow orderOut:nil];
        [self restoreWebViewToPatch];
    }
}

- (void)ensureExtWindow {
    if (_extWindow) return;
    NSRect rect = NSMakeRect(120, 120, 960, 640);
    _extWindow = [[NSWindow alloc] initWithContentRect:rect
                                             styleMask:NSWindowStyleMaskTitled |
                                                       NSWindowStyleMaskClosable |
                                                       NSWindowStyleMaskMiniaturizable |
                                                       NSWindowStyleMaskResizable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    [_extWindow setReleasedWhenClosed:NO];
    [_extWindow setDelegate:self];
    [_extWindow setTitle:@"gr.webview"];
    [_extWindow setCollectionBehavior:NSWindowCollectionBehaviorFullScreenPrimary];
    [_extWindow center];

    NSButton* fsBtn = [NSButton buttonWithTitle:@"Fullscreen" target:self action:@selector(toggleExtFullscreen:)];
    fsBtn.bezelStyle = NSBezelStyleRounded;
    fsBtn.controlSize = NSControlSizeSmall;
    NSTitlebarAccessoryViewController* acc = [[NSTitlebarAccessoryViewController alloc] init];
    acc.view = fsBtn;
    acc.layoutAttribute = NSLayoutAttributeTrailing;
    [_extWindow addTitlebarAccessoryViewController:acc];

    __weak PxWebViewBridge* weakSelf = self;
    [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^NSEvent*(NSEvent* ev) {
        PxWebViewBridge* strongSelf = weakSelf;
        if (strongSelf && strongSelf.popoutActive && strongSelf.extWindow && strongSelf.extWindow.isKeyWindow) {
            const NSEventModifierFlags mods = (ev.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask);
            if ((mods & NSEventModifierFlagCommand) &&
                [[ev.charactersIgnoringModifiers lowercaseString] isEqualToString:@"w"]) {
                [strongSelf.extWindow performClose:nil];
                return nil;
            }
        }
        return ev;
    }];
}

- (void)openPopoutWindow {
    [self ensureExtWindow];
    _popoutActive = YES;
    NSRect contentRect = [[_extWindow contentView] bounds];
    if (contentRect.size.width < 10) contentRect = NSMakeRect(0, 0, 960, 640);

    // Always move the single live _webView into _extWindow so state & sync_popout are 100% identical.
    // When _syncPopout is NO, captureFrame() skips snapshots (patch view freezes); when YES, captureFrame() mirrors it live.
    if ([_extWindow contentView] != _webView) {
        [_webView setFrame:contentRect];
        _webView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [_extWindow setContentView:_webView];
    }
    [_extWindow makeFirstResponder:_webView];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp activateIgnoringOtherApps:YES];
    [_extWindow makeKeyAndOrderFront:nil];
}

- (void)closePopoutWindow {
    if (_extWindow && _extWindow.isVisible) {
        [_extWindow orderOut:nil];
    }
    [self restoreWebViewToPatch];
}

- (void)syncContentToExtWebView {
    if (!_extWebView) return;
    if (_lastFile.length > 0) {
        NSURL* fileUrl = [NSURL fileURLWithPath:_lastFile];
        NSURL* dirUrl = [NSURL fileURLWithPath:@"/"];
        if (fileUrl && dirUrl) [_extWebView loadFileURL:fileUrl allowingReadAccessToURL:dirUrl];
    } else if (_lastHtml.length > 0) {
        [_extWebView loadHTMLString:_lastHtml baseURL:nil];
    } else if (_lastUrl.length > 0) {
        NSURL* url = [NSURL URLWithString:_lastUrl];
        if (url) [_extWebView loadRequest:[NSURLRequest requestWithURL:url]];
    }
}

- (void)handleCommand:(NSString*)line {
    if ([line hasPrefix:@"URL "]) {
        NSString* urlStr = [line substringFromIndex:4];
        self.lastUrl = urlStr;
        self.lastFile = nil;
        self.lastHtml = nil;
        NSURL* url = [NSURL URLWithString:urlStr];
        if (url) {
            [_webView loadRequest:[NSURLRequest requestWithURL:url]];
            if (_extWindow.isVisible) [_extWebView loadRequest:[NSURLRequest requestWithURL:url]];
        }
    } else if ([line hasPrefix:@"FILE "]) {
        NSString* pathStr = [line substringFromIndex:5];
        self.lastFile = pathStr;
        self.lastUrl = nil;
        self.lastHtml = nil;
        NSURL* fileUrl = [NSURL fileURLWithPath:pathStr];
        NSURL* dirUrl = [NSURL fileURLWithPath:@"/"];
        if (fileUrl && dirUrl) {
            [_webView loadFileURL:fileUrl allowingReadAccessToURL:dirUrl];
            if (_extWindow.isVisible) [_extWebView loadFileURL:fileUrl allowingReadAccessToURL:dirUrl];
        }
    } else if ([line hasPrefix:@"HTML "]) {
        NSString* htmlStr = [line substringFromIndex:5];
        self.lastHtml = htmlStr;
        self.lastFile = nil;
        self.lastUrl = nil;
        [_webView loadHTMLString:htmlStr baseURL:nil];
        if (_extWindow.isVisible) [_extWebView loadHTMLString:htmlStr baseURL:nil];
    } else if ([line isEqualToString:@"BACK"]) {
        if ([_webView canGoBack]) [_webView goBack];
        if (_extWindow.isVisible && [_extWebView canGoBack]) [_extWebView goBack];
    } else if ([line isEqualToString:@"FORWARD"]) {
        if ([_webView canGoForward]) [_webView goForward];
        if (_extWindow.isVisible && [_extWebView canGoForward]) [_extWebView goForward];
    } else if ([line isEqualToString:@"RELOAD"]) {
        [_webView reload];
        if (_extWindow.isVisible) [_extWebView reload];
    } else if ([line hasPrefix:@"JS "]) {
        NSString* jsStr = [line substringFromIndex:3];
        [_webView evaluateJavaScript:jsStr completionHandler:nil];
        if (_extWindow.isVisible) [_extWebView evaluateJavaScript:jsStr completionHandler:nil];
    } else if ([line hasPrefix:@"POPOUT "]) {
        int show = std::atoi([line UTF8String] + 7);
        if (show) [self openPopoutWindow];
        else [self closePopoutWindow];
    } else if ([line hasPrefix:@"SYNC_POPOUT "]) {
        _syncPopout = (std::atoi([line UTF8String] + 12) != 0);
    } else if ([line hasPrefix:@"FULLSCREEN "]) {
        int want = std::atoi([line UTF8String] + 11);
        if (!_popoutActive || !_extWindow.isVisible) [self openPopoutWindow];
        BOOL isFs = ((_extWindow.styleMask & NSWindowStyleMaskFullScreen) != 0);
        if ((want != 0) != isFs) {
            [_extWindow toggleFullScreen:nil];
        }
    } else if ([line hasPrefix:@"SIZE "]) {
        int w = 0, h = 0;
        if (std::sscanf([line UTF8String] + 5, "%d %d", &w, &h) == 2) {
            _viewWidth = clampDim(w, (int)GRAMSCI_WEBVIEW_MAX_W);
            _viewHeight = clampDim(h, (int)GRAMSCI_WEBVIEW_MAX_H);
            [_window setContentSize:NSMakeSize(_viewWidth, _viewHeight)];
            if (!_popoutActive || _syncPopout) {
                [_webView setFrame:NSMakeRect(0, 0, _viewWidth, _viewHeight)];
            }
        }
    } else if ([line hasPrefix:@"FPS "]) {
        [self startCaptureWithFps:std::atof([line UTF8String] + 4)];
    } else if ([line hasPrefix:@"OUT "]) {
        int w = 0, h = 0;
        if (std::sscanf([line UTF8String] + 4, "%d %d", &w, &h) == 2) {
            gOutW = (w > 0) ? clampDim(w, (int)GRAMSCI_WEBVIEW_MAX_W) : 0;
            gOutH = (h > 0) ? clampDim(h, (int)GRAMSCI_WEBVIEW_MAX_H) : 0;
        }
    } else if ([line hasPrefix:@"MOUSE "]) {
        char type[32]{};
        float x = 0.0f, y = 0.0f;
        int buttons = 0, mods = 0;
        if (std::sscanf([line UTF8String] + 6, "%31s %f %f %d %d", type, &x, &y, &buttons, &mods) >= 4) {
            NSString* js = [NSString stringWithFormat:@"if(window.pd && window.pd._synthMouse) window.pd._synthMouse('%s', %f, %f, %d, %d);",
                            type, x, y, buttons, mods];
            [_webView evaluateJavaScript:js completionHandler:nil];
        }
    } else if ([line isEqualToString:@"QUIT"]) {
        [NSApp terminate:nil];
    }
}

@end

int main(int argc, char* argv[]) {
    @autoreleasepool {
        if (argc < 5) {
            std::fprintf(stderr, "usage: webview_host <width> <height> <shm_path> <fps>\n");
            return 1;
        }
        int w = std::atoi(argv[1]);
        int h = std::atoi(argv[2]);
        const char* shmPath = argv[3];
        double fps = std::max(2.0, std::atof(argv[4]));
        if (argc > 6) {
            gAudioIn = std::clamp(std::atoi(argv[5]), 0, static_cast<int>(GRAMSCI_WEBVIEW_AUDIO_CHANNELS));
            gAudioOut = std::clamp(std::atoi(argv[6]), 0, static_cast<int>(GRAMSCI_WEBVIEW_AUDIO_CHANNELS));
        }

        int fd = open(shmPath, O_RDWR | O_CREAT, 0600);
        if (fd < 0) { std::perror("open shm"); return 1; }
        if (ftruncate(fd, (off_t)GRAMSCI_WEBVIEW_SHM_BYTES) != 0) { std::perror("ftruncate"); return 1; }
        void* base = mmap(nullptr, GRAMSCI_WEBVIEW_SHM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (base == MAP_FAILED) { std::perror("mmap"); return 1; }
        // Mapped on both sides: the name is no longer needed. Removed here because Pd may quit before the first
        // picture arrives. Only the names gr.webview makes: a tool that runs the helper alone may still open its file.
        if (std::strstr(shmPath, "/gramsci_wv_")) unlink(shmPath);
        gShm = static_cast<WebViewShmHeader*>(base);
        gRingOut = webviewShmAudio(base, 0);
        gRingIn = webviewShmAudio(base, 1);
        if (gShm->magic != GRAMSCI_WEBVIEW_SHM_MAGIC) {
            gShm->width = gShm->height = gShm->stride = gShm->active_slot = 0;
            gShm->frame_hash = 0;
            gShm->seq.store(0, std::memory_order_relaxed);
            gShm->ack_seq.store(0, std::memory_order_relaxed);
            gShm->magic = GRAMSCI_WEBVIEW_SHM_MAGIC;
        }
        gLastPublish = std::chrono::steady_clock::now();

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSMenu* mainMenu = [[NSMenu alloc] init];
        NSMenuItem* appMenuItem = [[NSMenuItem alloc] init];
        [mainMenu addItem:appMenuItem];
        NSMenu* appMenu = [[NSMenu alloc] init];
        [appMenu addItemWithTitle:@"Close Window" action:@selector(performClose:) keyEquivalent:@"w"];
        [appMenuItem setSubmenu:appMenu];
        [NSApp setMainMenu:mainMenu];

        PxWebViewBridge* bridge = [[PxWebViewBridge alloc] initWithWidth:w height:h];

        std::thread reader([bridge]() {
            std::string line;
            while (std::getline(std::cin, line)) {
                NSString* nsLine = [NSString stringWithUTF8String:line.c_str()];
                if (nsLine) {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        [bridge handleCommand:nsLine];
                    });
                }
                if (line == "QUIT") break;
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                [NSApp terminate:nil];
            });
        });
        reader.detach();

        [bridge startCaptureWithFps:fps];
        if (gAudioIn > 0) {
            [NSTimer scheduledTimerWithTimeInterval:0.02 repeats:YES block:^(NSTimer*) { [bridge pumpAudioIn]; }];
        }

        [NSApp run];
    }
    return 0;
}
