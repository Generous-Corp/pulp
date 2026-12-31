# Host track information

A plug-in can ask what the host says about the track it sits on: its name,
colour and a few related facts. Use it to label the editor ("on Break"), tint
it, or name exported files.

```cpp
#include <pulp/format/processor.hpp>

const pulp::format::HostTrackInfo info = processor.host_track_info();
if (info.name)
    title = "on " + *info.name;
```

Every field is optional. An empty optional means the host did not report it;
an empty string is a name the host reported as empty. Nothing is defaulted, and
some hosts never send anything, so write the editor to look right without it.

## Being told about changes

Override the processor hook:

```cpp
void on_host_track_info_changed(const pulp::format::HostTrackInfo& info) override;
```

An editor that is not the processor subscribes instead. The callback does not
replay the current value, so read it right after subscribing; read first and a
change in between is missed. Destroying the subscription removes
the callback and waits for a call that is running on another thread, so the
editor may be freed right after. The callback must therefore not wait for
another thread, such as the UI thread; post work to it instead. The same goes
for the hook above. The subscription may safely outlive the processor.

```cpp
subscription_ = processor.subscribe_host_track_info(
    [this](const pulp::format::HostTrackInfo& info) { refresh(info); });
refresh(processor.host_track_info());
```

Both run on the thread the host delivers on: usually main or control, but an
AU v2 host or Pro Tools may use any non-audio thread, so move UI work to the UI
thread. They run only when the value differs from the last one, processor first.
The value may arrive before `prepare()`, while the editor is open, repeatedly,
or never. Instances are independent.

None of this is for the audio thread: `host_track_info()` locks and copies. If
`process()` needs a fact such as `is_master`, store it in an atomic from the
hook.

## Which application is hosting

`Processor::host_name()` is what the host calls itself, empty when it has not
said. Read it, or follow it with `subscribe_host_name()` /
`on_host_name_changed()`; the threading rules are those above.

| Format | Source |
|---|---|
| AU v2 | `kAudioUnitProperty_AUHostIdentifier`, whenever the host writes it |
| AU v3, LV2, WAM, standalone | not reported |
| VST3, CLAP, AAX | not connected yet |

The string is passed through as sent: it may be a product name or something
like a bundle identifier, so match it loosely. It differs from
`runtime_context().host_reported_name`, which is fixed at construction and for
Audio Units is the identifier of the process, which need not be the DAW (Logic
runs AU v2 plug-ins in a separate hosting process). Host accommodations are
resolved at construction and are not revisited when the name arrives.

## Strings

Host strings are untrusted. They arrive as valid UTF-8 (bad sequences and
unpaired UTF-16 surrogates become U+FFFD), with control characters and line
separators removed, cut at 512 bytes. A name is still arbitrary text: sanitize
it again before using it as a file name (path separators, `..`, reserved
names).

## Colour

`HostTrackColor` is 8 bits per channel, straight alpha. Neither VST3 nor CLAP
states a colour space; treat it as sRGB.

## What each format delivers

| Format | Source | Fields | Notes |
|---|---|---|---|
| AU v2 | `kAudioUnitProperty_ContextName` | name | Removing the property is not reported by the Audio Unit SDK, so the last name stays. |
| AU v3 | `AUAudioUnit.contextName` | name | A set off the main thread is delivered on the main queue. |
| VST3, CLAP, AAX | not connected yet | | |
| LV2 | none | | |
| WAM | none | | |
| Standalone, headless | none | | |

A host implements each of these or not as it chooses. The adapters are tested
against stand-in hosts; none of this has been checked in a real DAW yet.

## Hosting

Pulp's own hosting (`pulp::host::PluginSlot`) does not pass track information to
hosted plug-ins yet.

## Limits

A hot-reloaded logic library receives the current values just after it is
swapped in, so not yet in its own `prepare()`, and on the thread that did the
reload. The initial logic has them before `prepare()`.

Processors held inside graph nodes (`BakedGraphProcessor`,
`ProcessorNodeAdapter`) receive nothing.
