// macOS implementation of gr_props.h (see the header)
#import <Cocoa/Cocoa.h>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "gr_props.h"

namespace {
std::recursive_mutex g_mtx;
std::map<void*, gr_props::Callback> g_live;   // paineis abertos -> callback
}

static NSColor* colorFromHex(NSString* hex) {
    NSString* h = [hex hasPrefix:@"#"] ? [hex substringFromIndex:1] : hex;
    if (h.length < 6) return [NSColor blackColor];
    unsigned v = 0;
    [[NSScanner scannerWithString:[h substringToIndex:6]] scanHexInt:&v];
    return [NSColor colorWithSRGBRed:((v >> 16) & 255) / 255.0 green:((v >> 8) & 255) / 255.0
                                blue:(v & 255) / 255.0 alpha:1.0];
}

static NSString* hexFromColor(NSColor* c) {
    NSColor* s = [c colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    if (!s) return @"#000000";
    return [NSString stringWithFormat:@"#%02X%02X%02X", (int)lroundf(s.redComponent * 255),
            (int)lroundf(s.greenComponent * 255), (int)lroundf(s.blueComponent * 255)];
}

static std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t i = 0;
    while (true) {
        size_t j = s.find(sep, i);
        if (j == std::string::npos) { out.push_back(s.substr(i)); break; }
        out.push_back(s.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

// Each external carries its own copy of this file and there is a single Objective-C runtime in the
// process: the class names must differ in each binary (GR_PROPS_SUFFIX comes from the Makefile).
#ifdef GR_PROPS_SUFFIX
#define GR_JOIN2(a, b) a##_##b
#define GR_JOIN(a, b) GR_JOIN2(a, b)
#define GrPropsPanel GR_JOIN(GrPropsPanel, GR_PROPS_SUFFIX)
#define GrPropsController GR_JOIN(GrPropsController, GR_PROPS_SUFFIX)
#endif

// Panel that closes with Cmd+W and Esc. performKeyEquivalent: runs before the main menu, so
// Cmd+W does not reach PlugData's "Close" (which would close the patch).
@interface GrPropsPanel : NSPanel
@end
@implementation GrPropsPanel
- (BOOL)performKeyEquivalent:(NSEvent*)e {
    NSEventModifierFlags m = e.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
    if (m == NSEventModifierFlagCommand && [e.charactersIgnoringModifiers isEqualToString:@"w"]) {
        [self performClose:nil];
        return YES;
    }
    return [super performKeyEquivalent:e];
}
- (void)cancelOperation:(id)sender { [self performClose:sender]; }   // Esc
- (BOOL)canBecomeKeyWindow { return YES; }
@end

@interface GrPropsController : NSObject <NSWindowDelegate, NSTextFieldDelegate>
@property(nonatomic) void* key;
@property(nonatomic, strong) NSPanel* panel;
@property(nonatomic, strong) NSMutableArray<NSDictionary*>* items;     // by tag: kind/method/controls
@end

static NSMutableDictionary<NSValue*, GrPropsController*>* g_panels;

@implementation GrPropsController

- (void)send:(NSString*)kind method:(NSString*)method value:(NSString*)value {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    auto it = g_live.find(self.key);
    if (it == g_live.end() || !it->second) return;
    it->second(self.key, kind.UTF8String, method.UTF8String, value.UTF8String);
}

- (void)fieldAction:(NSTextField*)f {
    NSDictionary* d = self.items[f.tag];
    [self send:d[@"kind"] method:d[@"method"] value:f.stringValue];
}

- (void)checkAction:(NSButton*)b {
    NSDictionary* d = self.items[b.tag];
    [self send:d[@"kind"] method:d[@"method"] value:(b.state == NSControlStateValueOn ? @"1" : @"0")];
}

- (void)comboAction:(NSPopUpButton*)p {
    NSDictionary* d = self.items[p.tag];
    [self send:d[@"kind"] method:d[@"method"] value:[NSString stringWithFormat:@"%ld", (long)p.indexOfSelectedItem]];
}

- (void)wellAction:(NSColorWell*)w {
    NSDictionary* d = self.items[w.tag];
    NSString* hex = hexFromColor(w.color);
    ((NSTextField*)d[@"field"]).stringValue = hex;
    [self send:d[@"kind"] method:d[@"method"] value:hex];
}

- (void)colorFieldAction:(NSTextField*)f {
    NSDictionary* d = self.items[f.tag];
    ((NSColorWell*)d[@"well"]).color = colorFromHex(f.stringValue);
    [self send:d[@"kind"] method:d[@"method"] value:f.stringValue];
}

- (void)controlTextDidEndEditing:(NSNotification*)n {
    NSTextField* f = n.object;
    if (![f isKindOfClass:[NSTextField class]] || f.tag < 0 || f.tag >= (NSInteger)self.items.count) return;
    NSDictionary* d = self.items[f.tag];
    if ([d[@"kind"] isEqualToString:@"color"]) [self colorFieldAction:f];
    else [self fieldAction:f];
}

- (void)windowWillClose:(NSNotification*)n {
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        g_live.erase(self.key);
    }
    [g_panels removeObjectForKey:[NSValue valueWithPointer:self.key]];
}
@end

namespace gr_props {

void open(void* key, const char* title, const char* spec, Callback cb) {
    std::string t = title ? title : "properties", sp = spec ? spec : "";
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        g_live[key] = cb;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!g_panels) g_panels = [NSMutableDictionary dictionary];
        NSValue* k = [NSValue valueWithPointer:key];
        GrPropsController* old = g_panels[k];
        if (old) { [old.panel makeKeyAndOrderFront:nil]; return; }
        {
            std::lock_guard<std::recursive_mutex> lk(g_mtx);
            if (!g_live.count(key)) return;   // object removed before opening
        }

        GrPropsController* c = [GrPropsController new];
        c.key = key;
        c.items = [NSMutableArray array];
        NSMutableArray* rows = [NSMutableArray array];
        NSMutableArray<NSNumber*>* sectionRows = [NSMutableArray array];

        for (auto& itemStr : split(sp, '^')) {
            if (itemStr.empty()) continue;
            auto f = split(itemStr, '~');
            while (f.size() < 7) f.push_back("");
            NSString* kind = @(f[0].c_str());
            NSString* label = @(f[1].c_str());
            NSString* method = @(f[2].c_str());
            NSString* init = @(f[3].c_str());
            NSInteger tag = (NSInteger)c.items.count;
            NSMutableDictionary* d = [@{@"kind": kind, @"method": method} mutableCopy];
            [c.items addObject:d];

            if ([kind isEqualToString:@"section"]) {
                NSTextField* l = [NSTextField labelWithString:label];
                l.font = [NSFont boldSystemFontOfSize:13];
                [rows addObject:@[l, NSGridCell.emptyContentView]];
                [sectionRows addObject:@(rows.count - 1)];
                continue;
            }
            NSTextField* l = [NSTextField labelWithString:label];
            NSView* ctl = nil;
            if ([kind isEqualToString:@"bool"]) {
                NSButton* b = [NSButton checkboxWithTitle:@"" target:c action:@selector(checkAction:)];
                b.state = (init.intValue != 0) ? NSControlStateValueOn : NSControlStateValueOff;
                b.tag = tag;
                ctl = b;
            } else if ([kind isEqualToString:@"combo"]) {
                NSPopUpButton* p = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
                for (auto& o : split(f[6], '`')) if (!o.empty()) [p addItemWithTitle:@(o.c_str())];
                [p selectItemAtIndex:init.integerValue];
                p.target = c; p.action = @selector(comboAction:); p.tag = tag;
                ctl = p;
            } else if ([kind isEqualToString:@"color"]) {
                NSTextField* tf = [NSTextField textFieldWithString:init];
                tf.tag = tag; tf.delegate = c;
                [tf.widthAnchor constraintEqualToConstant:90].active = YES;
                NSColorWell* w = [[NSColorWell alloc] initWithFrame:NSMakeRect(0, 0, 44, 24)];
                w.color = colorFromHex(init);
                w.target = c; w.action = @selector(wellAction:); w.tag = tag;
                [w.widthAnchor constraintEqualToConstant:44].active = YES;
                [w.heightAnchor constraintEqualToConstant:24].active = YES;
                d[@"field"] = tf; d[@"well"] = w;
                NSStackView* sv = [NSStackView stackViewWithViews:@[tf, w]];
                sv.spacing = 6;
                ctl = sv;
            } else {   // float, int, text
                NSTextField* tf = [NSTextField textFieldWithString:init];
                tf.tag = tag; tf.delegate = c;
                [tf.widthAnchor constraintEqualToConstant:150].active = YES;
                ctl = tf;
            }
            [rows addObject:@[l, ctl]];
        }

        NSGridView* grid = [NSGridView gridViewWithViews:rows];
        grid.rowSpacing = 8; grid.columnSpacing = 12;
        [grid columnAtIndex:0].xPlacement = NSGridCellPlacementLeading;
        for (NSNumber* r : sectionRows) {
            NSGridRow* gr = [grid rowAtIndex:r.integerValue];
            [gr mergeCellsInRange:NSMakeRange(0, 2)];
            [grid cellAtColumnIndex:0 rowIndex:r.integerValue].xPlacement = NSGridCellPlacementLeading;
            gr.topPadding = 6;
        }
        grid.translatesAutoresizingMaskIntoConstraints = NO;

        NSPanel* p = [[GrPropsPanel alloc] initWithContentRect:NSMakeRect(200, 200, 340, 300)
                                                styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                  backing:NSBackingStoreBuffered defer:NO];
        p.title = @(t.c_str());
        p.releasedWhenClosed = NO;
        p.floatingPanel = YES;
        p.hidesOnDeactivate = NO;
        p.delegate = c;
        NSView* content = p.contentView;
        [content addSubview:grid];
        [NSLayoutConstraint activateConstraints:@[
            [grid.topAnchor constraintEqualToAnchor:content.topAnchor constant:16],
            [grid.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-16],
            [grid.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:16],
            [grid.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-16]]];
        [content layoutSubtreeIfNeeded];
        NSSize fit = grid.fittingSize;
        [p setContentSize:NSMakeSize(fit.width + 32, fit.height + 32)];
        c.panel = p;
        g_panels[k] = c;
        [p center];
        [p makeKeyAndOrderFront:nil];
    });
}

bool isOpen(void* key) {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    return g_live.count(key) != 0;
}

void close(void* key) {
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        g_live.erase(key);
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        GrPropsController* c = g_panels[[NSValue valueWithPointer:key]];
        if (c) [c.panel close];
    });
}

}
