# A/B track comparison

Build a dumper against `libipf` (see `.tmp/abdump.cpp` during development) that
loads an image and writes, per track, length, weak flag, overlap, MFM bytes and
byte timing.

Run it twice, with `IPF_BACKEND=vendor` and `IPF_BACKEND=own`, and compare. Weak
tracks are skipped because their data is randomized per load. Reference results
are in `README.md`.

## 40-image year regression (1987-1990)

10 random images per year from the Amiga IPF collection. Track comparison:
6676 tracks, 6273 non-fuzzy: 6272 bit-identical (length, overlap, MFM data,
timing), 403 fuzzy/unformatted skipped, 1 differing
(`StarGlider2.ipf` track 2: index write-splice region).

## Extended regression (20 more per year, 1987-1989)

Another 60 images, 10016 tracks, 9267 non-fuzzy: **9267/9267 bit-identical**,
749 fuzzy/unformatted skipped, 0 differences.

Combined with the previous run: 16692 tracks, 15540 non-fuzzy, 15539
bit-identical, 1 differing (`StarGlider2.ipf` track 2, index splice region).

## Wide regression (100 per year, 1987-1990)

100 requested per year (1987: 81 available after exclusions); 381 images,
63576 tracks, 58858 non-fuzzy: **58858/58858 bit-identical**, 4718
fuzzy/unformatted skipped, 0 differences.

Combined regression: 80268 tracks, 74398 non-fuzzy, 74397 bit-identical,
1 differing (`StarGlider2.ipf` track 2, index splice region).

## StarGlider2 track 2

Single-block track with the index inside the trailing gap. The overlap/splice
value now matches the reference; only the two MFM bytes at the forward/backward
gap boundary differ (backward-stream phase). The game boots to its title screen.
