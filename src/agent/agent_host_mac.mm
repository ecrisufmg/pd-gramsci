// gr_agent_host (macOS): helper process of [gr.agent]. Reads the object's messages on stdin, writes its
// own on stdout and shows the conversation in a native window (WKWebView, ui.html).
//
//   gr_agent_host --dir <folder with ui.html, rules.json and system_prompt.txt>
//
// GR_AGENT_NO_WINDOW=1 never opens the window (used by the tests).

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include "agent_app.h"

@interface GrAiController : NSObject <WKScriptMessageHandler, WKNavigationDelegate, NSWindowDelegate>
@property(strong) NSWindow* window;
@property(strong) WKWebView* web;
@end

static gragent::App* gApp = nullptr;
static GrAiController* gController = nil;
static NSString* gResources = nil;
static bool gReady = false;     // the page has said "ready"
static bool gNoWindow = false;

// above the other windows unless the user releases the pin (remembered between runs)
static bool pinned() {
    id v = [NSUserDefaults.standardUserDefaults objectForKey:@"pinned"];
    return v ? [v boolValue] : true;
}

@implementation GrAiController

- (void)show {
    if (gNoWindow) return;
    if (!self.window) [self build];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [self.window makeKeyAndOrderFront:nil];
    [self.window makeFirstResponder:self.web];
    [NSApp activateIgnoringOtherApps:YES];
    if (gReady) [self.web evaluateJavaScript:@"window.gragent && window.gragent.focus()" completionHandler:nil];
}

- (void)applyPin {
    self.window.level = pinned() ? NSFloatingWindowLevel : NSNormalWindowLevel;
    if (gReady)
        [self.web evaluateJavaScript:[NSString stringWithFormat:@"window.gragent.receive({type:'pin',pinned:%s})",
                                                                pinned() ? "true" : "false"]
                   completionHandler:nil];
}

- (void)build {
    NSWindow* w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 560, 680)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    w.title = @"gr.agent";
    w.releasedWhenClosed = NO;
    w.minSize = NSMakeSize(360, 360);
    w.delegate = self;
    // also over a full screen Pd, in the space where the user is
    w.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorMoveToActiveSpace;
    [w center];
    [w setFrameAutosaveName:@"gr.agent"];

    WKWebViewConfiguration* config = [[WKWebViewConfiguration alloc] init];
    [config.userContentController addScriptMessageHandler:self name:@"gragent"];
    WKWebView* web = [[WKWebView alloc] initWithFrame:w.contentView.bounds configuration:config];
    web.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    web.navigationDelegate = self;
    [w.contentView addSubview:web];
    self.window = w;
    self.web = web;
    [self applyPin];

    NSString* html = [NSString stringWithContentsOfFile:[gResources stringByAppendingPathComponent:@"ui.html"]
                                               encoding:NSUTF8StringEncoding
                                                  error:nil];
    [web loadHTMLString:html ?: @"<p>ui.html not found</p>" baseURL:nil];
}

- (void)userContentController:(WKUserContentController*)c didReceiveScriptMessage:(WKScriptMessage*)message {
    if (![message.body isKindOfClass:[NSString class]] || !gApp) return;
    const gragent::json m = gragent::json::parse([(NSString*)message.body UTF8String], nullptr, false);
    if (!m.is_object()) return;
    const std::string op = gragent::str(m, "op");
    if (op == "pin") {
        [NSUserDefaults.standardUserDefaults setBool:m.value("value", true) forKey:@"pinned"];
        [self applyPin];
        return;
    }
    if (op == "ready") gReady = true;
    gApp->fromUi(m);
    if (op == "ready") [self applyPin];
}

// the page never leaves ui.html
- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationAction:(WKNavigationAction*)action
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
    NSString* scheme = action.request.URL.scheme;
    decide([scheme isEqualToString:@"about"] ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    [sender orderOut:nil];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    return NO;
}

@end

// standard menus: without them Cmd+C, Cmd+V, Cmd+A... do nothing in the page
static void buildMenus() {
    NSMenu* bar = [[NSMenu alloc] init];
    auto submenu = [&](NSString* title) {
        NSMenuItem* item = [bar addItemWithTitle:title action:nil keyEquivalent:@""];
        NSMenu* menu = [[NSMenu alloc] initWithTitle:title];
        item.submenu = menu;
        return menu;
    };
    NSMenu* app = submenu(@"gr.agent");
    [app addItemWithTitle:@"Hide gr.agent" action:@selector(hide:) keyEquivalent:@"h"];
    [app addItemWithTitle:@"Close Window" action:@selector(performClose:) keyEquivalent:@"q"];
    NSMenu* edit = submenu(@"Edit");
    [edit addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [edit addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    [edit addItem:[NSMenuItem separatorItem]];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    NSMenu* win = submenu(@"Window");
    [win addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [win addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    NSApp.mainMenu = bar;
}

int main(int argc, const char** argv) {
    @autoreleasepool {
        std::string dir;
        for (int i = 1; i + 1 < argc; ++i)
            if (std::string(argv[i]) == "--dir") dir = argv[i + 1];
        if (dir.empty()) {
            fprintf(stderr, "usage: gr_agent_host --dir <resources>\n");
            return 2;
        }
        signal(SIGPIPE, SIG_IGN);
        const char* quiet = getenv("GR_AGENT_NO_WINDOW");
        gNoWindow = quiet && *quiet && std::string(quiet) != "0";
        gResources = [NSString stringWithUTF8String:dir.c_str()];

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        gController = [[GrAiController alloc] init];
        buildMenus();

        static std::mutex outMutex;
        gragent::App::Hooks hooks;
        hooks.toPd = [](const std::vector<std::string>& fields) {
            const std::string line = gragent::encodeLine(fields);
            std::lock_guard<std::mutex> lk(outMutex);
            size_t done = 0;
            while (done < line.size()) {
                const ssize_t n = write(1, line.data() + done, line.size() - done);
                if (n <= 0) break;
                done += static_cast<size_t>(n);
            }
        };
        hooks.toUi = [](const gragent::json& m) {
            const std::string text = m.dump(-1, ' ', false, gragent::json::error_handler_t::replace);
            NSString* body = [NSString stringWithUTF8String:text.c_str()];
            NSString* patch = gragent::str(m, "type") == "snapshot"
                                  ? [NSString stringWithUTF8String:gragent::str(m, "patch").c_str()] : nil;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!gReady || !body) return;   // a snapshot is sent when the page is ready
                if (patch) gController.window.title = [@"gr.agent - " stringByAppendingString:patch];
                [gController.web evaluateJavaScript:[NSString stringWithFormat:@"window.gragent.receive(%@)", body]
                                  completionHandler:nil];
            });
        };
        hooks.openUrl = [](const std::string& url) {
            NSString* s = [NSString stringWithUTF8String:url.c_str()];
            dispatch_async(dispatch_get_main_queue(), ^{
                NSURL* u = s ? [NSURL URLWithString:s] : nil;
                if (u) [[NSWorkspace sharedWorkspace] openURL:u];
            });
        };
        hooks.showWindow = [] {
            dispatch_async(dispatch_get_main_queue(), ^{ [gController show]; });
        };
        gApp = new gragent::App(dir, hooks);

        // the object's messages; the helper ends with its standard input (Pd closed or crashed)
        std::thread([] {
            std::string pending;
            char buf[4096];
            for (;;) {
                const ssize_t n = read(0, buf, sizeof buf);
                if (n <= 0) break;
                pending.append(buf, static_cast<size_t>(n));
                size_t nl;
                bool quit = false;
                while (!quit && (nl = pending.find('\n')) != std::string::npos) {
                    const auto fields = gragent::decodeLine(pending.substr(0, nl));
                    pending.erase(0, nl + 1);
                    if (fields[0] == "quit") quit = true;
                    else gApp->fromPd(fields);
                }
                if (quit) break;
            }
            gApp->shutdown();   // also stops a running AI process
            _exit(0);
        }).detach();

        signal(SIGTERM, SIG_IGN);
        dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0,
                                                        dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
        dispatch_source_set_event_handler(term, ^{
            gApp->shutdown();
            _exit(0);
        });
        dispatch_resume(term);

        [NSApp run];
    }
    return 0;
}
