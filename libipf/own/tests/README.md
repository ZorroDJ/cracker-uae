# Native IPF parser regressions and write metadata

Run from `libipf/own`:

```sh
c++ -std=c++11 -O2 -Wall ipf_own.cpp tests/test_ipf_own.cpp -o /tmp/test_ipf_own
/tmp/test_ipf_own
```

The self-contained fixtures cover contiguous weak cells, a weak field crossing
the index, raw-to-weak transitions, MFM clock recovery after weak data,
non-byte-aligned splice/track length, read-overlap compatibility and payload CRC.
No copyrighted disk image or CAPS dependency is needed for these regressions.

Passing an IPF filename instead emits a little-endian binary snapshot for
development differential tests; stdout is binary in that mode.

## Extended API

The existing three-argument `parse` entry point retains its defaults: byte-rounded
tracks and the three-cell read-overlap update. An overload supports write views:

```cpp
ipf_own::parse_options options;
options.update_overlap = false;
options.preserve_bit_length = true;
ipf_own::image decoded;
bool ok = ipf_own::parse(data, size, decoded, options);
```

These options correspond to CAPS `DI_LOCK_NOUPDATE` and `DI_LOCK_TRKBIT` behavior
for the tested data tracks. Weak cells remain marker 2, not ordinary bit 1.

Additional `track` members preserve the IMGE density type, initial bit position,
exact overlap in bits, per-byte density weights, low-level data/gap block ranges,
gap split/mode and weak ranges. The older `overlap` member remains in bytes.
Ranges can wrap around the track; weak areas remain distinct even if adjacent.

`byte_timing` contains absolute relative byte durations, generally around 1000;
it is empty for uniform density. It is not a nanosecond array or cumulative
timestamp array. The existing `timing` array is retained as a legacy interface.

Three weak-data defects are corrected: double position advancement while
marking cells, inherited raw mode on weak samples, and treating marker 2 as a
previous logical one when computing the next MFM clock.

The structs gain members, so callers must rebuild against the updated header.
The changes do not constitute a stable binary-ABI guarantee or a complete
protected-disk physical writing implementation.
