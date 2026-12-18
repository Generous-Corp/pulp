// Loads a built macOS AUv3 framework into this process, creates its audio unit
// through the framework's own AUAudioUnitFactory (no pluginkit, no
// AudioComponent registration), opens its editor in an off-screen window, and reads
// the editor back through its automation surface.
//
//   pulp-test-auv3-vellum-engine-probe <framework binary> <type> <subtype>
//       <manufacturer> <expect: scripted|auto> <out.png> [no-window]
//
// `no-window` leaves the controller's view out of any window, where the editor
// host presents nothing: the negative control that a capture with no
// presented frame fails.
//
// Exits 0 when the editor opened, its view tree is the expected one and it
// captured a PNG; prints the reason and exits non-zero otherwise.

#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudioKit/CoreAudioKit.h>
#include <objc/message.h>

#include <pulp/format/editor_automation.hpp>

#include <dlfcn.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

int fail(const std::string& why) {
    std::fprintf(stderr, "auv3-vellum-engine-probe: %s\n", why.c_str());
    return 1;
}

bool four_cc(const char* text, OSType& out) {
    if (std::strlen(text) != 4)
        return false;
    out = (OSType(uint8_t(text[0])) << 24) | (OSType(uint8_t(text[1])) << 16) |
          (OSType(uint8_t(text[2])) << 8) | OSType(uint8_t(text[3]));
    return true;
}

void pump(double seconds) {
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
}

// The contract view the controller opened the editor in: the subview that
// answers -editorAutomation.
NSView* contract_view_of(NSView* root) {
    for (NSView* view in root.subviews)
        if ([view respondsToSelector:@selector(editorAutomation)])
            return view;
    return nil;
}

bool contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 7 && !(argc == 8 && std::string(argv[7]) == "no-window"))
        return fail("usage: <framework binary> <type> <subtype> <manufacturer> "
                    "<scripted|auto> <out.png> [no-window]");
    const bool in_window = argc == 7;
    const std::string expect = argv[5];
    if (expect != "scripted" && expect != "auto")
        return fail("expect must be scripted or auto");

    AudioComponentDescription desc{};
    if (!four_cc(argv[2], desc.componentType) || !four_cc(argv[3], desc.componentSubType) ||
        !four_cc(argv[4], desc.componentManufacturer))
        return fail("type, subtype and manufacturer are four-character codes");

    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];

        if (dlopen(argv[1], RTLD_NOW | RTLD_LOCAL) == nullptr)
            return fail(std::string("dlopen failed: ") + dlerror());
        Class controller_class = NSClassFromString(@"PulpAUMacViewController");
        if (controller_class == nil)
            return fail("the framework defines no PulpAUMacViewController");

        NSViewController<AUAudioUnitFactory>* controller =
            (NSViewController<AUAudioUnitFactory>*)[[controller_class alloc] init];
        NSError* error = nil;
        AUAudioUnit* unit = [controller createAudioUnitWithComponentDescription:desc error:&error];
        if (unit == nil)
            return fail(std::string("createAudioUnit failed: ") +
                        (error ? error.localizedDescription.UTF8String : "no error"));
        // An AU host puts the controller's view in a window; the plug-in
        // editor host presents no frame for a view parented into a container
        // that is in no window. A borderless window far off-screen gives it
        // one without showing anything.
        NSView* host_view = controller.view; // loadView + viewDidLoad open the editor
        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(-30000, -30000, 400, 300)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        window.releasedWhenClosed = NO;
        if (in_window) {
            [window.contentView addSubview:host_view];
            [window orderFrontRegardless];
            [window setFrameOrigin:NSMakePoint(-30000, -30000)];
        }
        pump(0.2);

        NSView* contract_view = contract_view_of(host_view);
        if (contract_view == nil)
            return fail("the controller opened no contract editor view");
        // The probe holds the editor only through its automation surface, so
        // it needs editor_automation.hpp and none of the editor-host headers.
        using AutomationGetter = pulp::format::EditorAutomation* (*)(id, SEL);
        auto* automation = reinterpret_cast<AutomationGetter>(objc_msgSend)(contract_view, @selector
                                                                            (editorAutomation));
        if (automation == nullptr)
            return fail("the contract view holds no editor with an automation surface");

        std::string tree;
        if (!automation->observe("{\"what\":\"tree\"}", tree))
            return fail("the editor did not answer a tree query");
        std::printf("tree: %s\n", tree.c_str());
        // The scripted editor is what ui/main.js builds: one label with this
        // text, and no generated knob. AutoUi builds a knob per parameter and
        // never that label.
        const bool has_script_label = contains(tree, "auv3 scripted editor");
        const bool has_knob = contains(tree, "\"knob\"");
        if (expect == "scripted" && (!has_script_label || has_knob))
            return fail("expected the scripted editor's tree");
        if (expect == "auto" && (has_script_label || !has_knob))
            return fail("expected the generated parameter editor's tree");

        // The editor presents once its document is ready and the window has
        // taken it; on a slow or virtual GPU that can take longer than the
        // pump above. Capture as soon as it can, within a bound, so a blank
        // editor still fails here.
        constexpr double kCaptureBoundSeconds = 10.0;
        std::vector<std::uint8_t> png;
        NSDate* deadline = [NSDate dateWithTimeIntervalSinceNow:kCaptureBoundSeconds];
        int attempts = 0;
        while (true) {
            ++attempts;
            if (automation->capture_png(png))
                break;
            if ([deadline timeIntervalSinceNow] <= 0)
                return fail("no frame presented within " +
                            std::to_string(int(kCaptureBoundSeconds)) + " s (" +
                            std::to_string(attempts) + " capture attempts)");
            pump(0.05);
        }
        std::printf("captured after %d attempt(s)\n", attempts);
        static const std::uint8_t kSignature[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        if (png.size() < sizeof kSignature ||
            std::memcmp(png.data(), kSignature, sizeof kSignature) != 0)
            return fail("the capture is not a PNG");
        std::ofstream(argv[6], std::ios::binary)
            .write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
        std::printf("captured %zu bytes to %s\n", png.size(), argv[6]);

        // Tear down the way a host does: drop the view, then the unit.
        [controller.view removeFromSuperview];
        [window orderOut:nil];
        [window release];
        [controller release];
        pump(0.1);
    }
    return 0;
}
