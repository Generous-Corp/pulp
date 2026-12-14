# Preview an exact MIDI parameter write

A synth editor can use this SDK header to turn a device's MIDI parameter
number and integer value into Control Change bytes without a state mapping.
This example prints a 14-bit NRPN write on MIDI channel 3. It leaves device
selection, sending, and pacing to the application.

```sh
cmake -S examples/midi-parameter-write -B build/midi-parameter-write -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/path/to/pulp-sdk
cmake --build build/midi-parameter-write
build/midi-parameter-write/pulp-midi-parameter-write
ctest --test-dir build/midi-parameter-write --output-on-failure
```

`MidiParameterWrite::encode` returns an owning sequence. A 7-bit write has
three messages and a 14-bit write has four. Check the result before sending
and keep its messages together on the same channel. The encoder leaves the
parameter selected and reserves address `0x3fff` in both parameter families,
matching Pulp's MIDI parser.
