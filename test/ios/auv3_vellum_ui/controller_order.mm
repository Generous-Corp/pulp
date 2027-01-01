// Opens an editor through the iOS AUv3 view controller with the audio unit set first and with the view loaded first.
// Everything the controller calls is replaced here; tools/scripts/test_ios_auv3_vellum_simulator.py compiles this file
// with the controller (CONTROLLER_SOURCE) and runs it in a simulator, without a window.

#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudioKit/CoreAudioKit.h>
#import <UIKit/UIKit.h>
#include <cstdio>
#include <cstdlib>
#include <string_view>

#define PULP_AUV3_VIEW_EDITOR 0
#define PULP_AUV3_CONTRACT_VIEW_CLASS FakeContractView

static bool blocked = false;
static int opened = 0, closed = 0, errors = 0;

namespace pulp {
namespace state {
struct StateStore {};
} // namespace state
namespace runtime {
template <typename... T> void log_info(T&&...) {}
template <typename... T> void log_error(T&&...) {
    ++errors;
}
} // namespace runtime
namespace format {
struct Processor {
    void* editor_factory() {
        return this;
    }
    void set_editor_resize_handler(const void*, decltype(nullptr)) {}
};
struct ContractSessionRegistry {};
namespace detail {
inline bool editor_launch_blocked_by_environment() {
    return blocked;
}
} // namespace detail
namespace plugin_state_io {
struct StateKeeper {};
struct WindowAttempt {
    WindowAttempt(StateKeeper*, const state::StateStore&, const Processor&) {}
    void opened() {}
};
} // namespace plugin_state_io
} // namespace format
} // namespace pulp

@interface FakeContractView : UIView
+ (instancetype)openViewForProcessor:(pulp::format::Processor*)processor
                               store:(pulp::state::StateStore*)store
                            registry:(pulp::format::ContractSessionRegistry*)registry
                       resizeRequest:(BOOL (^)(CGSize))request;
- (void)closeEditor;
@end
@implementation FakeContractView
+ (instancetype)openViewForProcessor:(pulp::format::Processor*)processor
                               store:(pulp::state::StateStore*)store
                            registry:(pulp::format::ContractSessionRegistry*)registry
                       resizeRequest:(BOOL (^)(CGSize))request {
    ++opened;
    return [[self alloc] initWithFrame:CGRectMake(0, 0, 320, 200)];
}
- (void)closeEditor {
    ++closed;
}
@end

static AudioComponentDescription description() {
    return {kAudioUnitType_MusicDevice, 'Test', 'Pulp', 0, 0};
}

@interface PulpAudioUnit : AUAudioUnit
@end
@implementation PulpAudioUnit {
    pulp::format::Processor _processor;
    pulp::state::StateStore _store;
    pulp::format::ContractSessionRegistry _sessions;
    pulp::format::plugin_state_io::StateKeeper _keeper;
}
- (pulp::format::Processor*)pulpProcessor {
    return &_processor;
}
- (pulp::state::StateStore*)pulpStore {
    return &_store;
}
- (pulp::format::ContractSessionRegistry*)pulpContractSessions {
    return &_sessions;
}
- (pulp::format::plugin_state_io::StateKeeper*)pulpStateKeeper {
    return &_keeper;
}
@end

#include CONTROLLER_SOURCE

static void expect(std::string_view order, PulpAUViewController* controller, int wanted) {
    int shown = 0;
    for (UIView* view in controller.view.subviews)
        shown += [view isKindOfClass:[FakeContractView class]];
    if (opened == wanted && closed == 0 && shown == wanted && errors == 0)
        return;
    std::printf("PROOF-FAIL controller-order: %.*s: opened %d, closed %d, shown %d, errors %d; "
                "wanted %d open\n",
                static_cast<int>(order.size()), order.data(), opened, closed, shown, errors,
                wanted);
    std::exit(1);
}

int main() {
    @autoreleasepool {
        NSError* error = nil;
        PulpAudioUnit* unit = [[PulpAudioUnit alloc] initWithComponentDescription:description()
                                                                            error:&error];
        if (!unit) {
            std::printf("the simulator made no audio unit: %s\n", error.description.UTF8String);
            return 2;
        }
        PulpAUViewController* unitFirst = [[PulpAUViewController alloc] init];
        unitFirst.audioUnit = unit;
        if (unitFirst.isViewLoaded || opened) {
            std::printf("PROOF-FAIL controller-order: an editor opened before the host asked for "
                        "the view\n");
            return 1;
        }
        [unitFirst loadViewIfNeeded];
        expect("audio unit first", unitFirst, 1);

        opened = closed = 0;
        PulpAUViewController* viewFirst = [[PulpAUViewController alloc] init];
        [viewFirst loadViewIfNeeded];
        expect("view without an audio unit", viewFirst, 0);
        viewFirst.audioUnit = unit;
        expect("view first", viewFirst, 1);

        opened = closed = 0;
        blocked = true;
        PulpAUViewController* headless = [[PulpAUViewController alloc] init];
        headless.audioUnit = unit;
        [headless loadViewIfNeeded];
        expect("editors disabled", headless, 0);
        std::printf("PROOF controller-order: one editor in both orders\n");
    }
    return 0;
}
