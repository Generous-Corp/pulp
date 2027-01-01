// Channel messages have either two or three wire bytes. Keep this check at the
// page boundary so a malformed event never reaches a worklet port.
export function midiMessage(bytes) {
  const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  const status = data[0];
  if (status === 0xf0 && data.length >= 2 && data.at(-1) === 0xf7) {
    if (data.subarray(1, -1).some((value) => value > 0x7f)) throw new RangeError("invalid seven-bit SysEx payload");
    return { data, sysex: true };
  }
  if (status < 0x80 || status > 0xef) throw new RangeError("unsupported MIDI message");
  const length = (status & 0xf0) === 0xc0 || (status & 0xf0) === 0xd0 ? 2 : 3;
  if (data.length !== length || [...data.slice(1)].some((value) => value > 0x7f)) {
    throw new RangeError("invalid MIDI message length or data");
  }
  return { data, sysex: false };
}
