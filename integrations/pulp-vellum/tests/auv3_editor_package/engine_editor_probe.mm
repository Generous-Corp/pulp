// Loads a built macOS AUv3 framework into this process, creates its audio unit
// through the framework's own AUAudioUnitFactory (no pluginkit, no
// AudioComponent registration), opens its editor with no window, and reads the
// editor back through its automation surface.
//
//   pulp-test-auv3-vellum-engine-probe <framework binary> <type> <subtype>
//       <manufacturer> <expect: scripted|auto> <out.png>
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
    if (argc != 7)
        return fail("usage: <framework binary> <type> <subtype> <manufacturer> "
                    "<scripted|auto> <out.png>");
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
        (void)controller.view; // loadView + viewDidLoad open the editor
        pump(0.2);

        NSView* contract_view = contract_view_of(controller.view);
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

        std::vector<std::uint8_t> png;
        if (!automation->capture_png(png))
            return fail("the editor captured no frame");
        static const std::uint8_t kSignature[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        if (png.size() < sizeof kSignature ||
            std::memcmp(png.data(), kSignature, sizeof kSignature) != 0)
            return fail("the capture is not a PNG");
        std::ofstream(argv[6], std::ios::binary)
            .write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
        std::printf("captured %zu bytes to %s\n", png.size(), argv[6]);

        // Tear down the way a host does: drop the view, then the unit.
        [controller.view removeFromSuperview];
        [controller release];
        pump(0.1);
    }
    return 0;
}
