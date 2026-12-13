# Add a parameter and a knob

This page adds a `Drive` parameter to the effect from
[Getting Started](getting-started.md), uses it in `process()`, and puts a
knob for it in the editor. The file names assume the project is called
`my-plugin`.

## Declare the parameter

Parameters live in the processor's `StateStore`. Each one has a numeric ID.
Hosts save automation and sessions by that ID, so never renumber a parameter
once it has shipped.

In `src/my_plugin.hpp`, add an ID:

```cpp
enum ParamIDs : pulp::state::ParamID {
    kMix = 1,
    kDrive = 2,
};
```

Register it in `define_parameters()`, next to `Mix`. The range is minimum,
maximum, default:

```cpp
store.add_parameter({
    .id = kDrive,
    .name = "Drive",
    .unit = "dB",
    .range = {0.0f, 24.0f, 0.0f},
});
```

Every format adapter reads this list, so the parameter appears in VST3, AU,
CLAP and the standalone app with no further work.

## Read it on the audio thread

Resolve a reader for it in `prepare()`, which runs off the audio thread. Then
reading it in `process()` is one atomic load with no lookup.

```cpp
// in the class
pulp::state::ParamReader drive_;

// in prepare()
drive_ = state().param_reader(kDrive);
```

In `src/my_plugin.cpp`, replace the pass-through with a clipper:

```cpp
const float mix = mix_.get() / 100.0f;
const float drive = std::pow(10.0f, drive_.get() / 20.0f);
// ...
pulp::audio::buffer_ops::map_samples(
    input.channel_ptr(ch), output.channel_ptr(ch), n, [mix, drive](float dry) {
        const float wet = std::clamp(dry * drive, -1.0f, 1.0f);
        return dry * (1.0f - mix) + wet * mix;
    });
```

At the default of 0 dB the clipper passes audio through unchanged, so the
generated tests, which check exact output levels, still pass. `process()` must
not allocate, lock or wait. Reading parameters through a
`ParamReader` keeps to that. [How it works](../concepts/architecture.md)
explains the thread model.

## The knob

Rebuild with `pulp build` and run with `pulp run`. The generated editor shows a
control for every parameter, so `Drive` is already there.

If you created the project with `--ui vellum` (Apple Silicon only), the editor
is a view you own in
`src/my_plugin_view.hpp`. Add a knob in the view's constructor, after the `Mix`
knob, and bind it to the parameter by name:

```cpp
auto drive = std::make_unique<::vellum::view::Knob>();
drive->set_label("Drive");
drive->flex().preferred_width = 100.0f;
drive->flex().preferred_height = 100.0f;
drive_knob_ = drive.get();
add_child(std::move(drive));
drive_binding_ = ::vellum::view::bind_parameter(*drive_knob_, env.params,
                                                env.params.resolve("Drive"));
```

and two members:

```cpp
::vellum::view::Knob* drive_knob_ = nullptr;
::vellum::view::ParameterBinding drive_binding_;
```

The binding works in both directions. Dragging the knob is a host gesture, so
it records automation and groups undo. Automation and preset loads move the
knob. Layout is flexbox; the
[Vellum documentation](https://github.com/Generous-Corp/vellum) covers widgets
and styling. An editor can also be a script; see
[Scripted editors](scripted-editors.md).

## Test it

The generated test runs the processor with no DAW. Add a case that sets
`Drive` and checks the output:

```cpp
TEST_CASE("Drive clips a loud signal") {
    pulp::format::HeadlessHost host(my_plugin::create_my_plugin);
    host.prepare(48000, 512);
    host.state().set_value(my_plugin::kDrive, 24.0f);

    pulp::audio::Buffer<float> in(2, 512), out(2, 512);
    for (std::size_t i = 0; i < 512; ++i)
        in.channel(0)[i] = in.channel(1)[i] = 0.9f;
    const float* in_ptrs[] = {in.channel(0).data(), in.channel(1).data()};
    pulp::audio::BufferView<const float> iv(in_ptrs, 2, 512);
    auto ov = out.view();
    host.process(ov, iv);

    // 24 dB of drive pushes 0.9 past full scale, so it clips to 1.
    REQUIRE(out.channel(0)[0] == 1.0f);
}
```

Run it with `pulp test`. [Test without a DAW](test-without-a-daw.md) covers the
rest of the testing tools.
</content>
</invoke>
