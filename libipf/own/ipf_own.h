#ifndef LIBIPF_OWN_H
#define LIBIPF_OWN_H

#include <cstdint>
#include <cstddef>
#include <map>
#include <vector>

namespace ipf_own {

struct cell_range {
	uint32_t start = 0, size = 0; // cell coordinates; may wrap at bitlen
};

/* Low-level IPF blocks, not filesystem or decoded logical sectors. */
struct block_info {
	uint32_t descriptor_data = 0, descriptor_gap = 0;
	uint32_t data_size = 0, gap_size = 0;
	uint32_t data_start = 0, gap_start = 0;
	uint32_t gap_before = 0, gap_after = 0;
	uint32_t before_mode = 0, after_mode = 0;
	uint32_t cell_type = 0, encoding = 0;
};

struct parse_options {
	/* Reading historically flips three overlap cells. Writers need the
	 * original cells instead (CAPS DI_LOCK_NOUPDATE semantics). */
	bool update_overlap = true;
	/* Preserve non-byte-aligned rings (CAPS DI_LOCK_TRKBIT). Legacy reads
	 * keep their byte-rounded buffer and final-gap padding by default. */
	bool preserve_bit_length = false;
};

struct track {
	std::vector<uint8_t> cells;   // per cell: 0, 1, 2 = weak
	std::vector<uint32_t> timing; // legacy timing representation; see byte_timing
	int bitlen = 0;
	int overlap = -1;
	bool weak = false;
	bool variant = false;
	uint32_t density_type = 0; // IMGE density type, not a sector format
	uint32_t start_bit = 0;
	int overlap_bit = -1;     // exact splice; overlap above remains in bytes
	/* Absolute relative durations per encoded byte, normally around 1000.
	 * These are neither nanoseconds nor cumulative timestamps. Empty for
	 * uniform density. Kept separate from the legacy timing array. */
	std::vector<uint32_t> byte_timing;
	std::vector<block_info> blocks;
	std::vector<cell_range> weak_ranges;
};

struct image {
	std::map<int, track> tracks;
	int min_cyl = 0, max_cyl = 0, min_head = 0, max_head = 0;
};

/* Parse a complete IPF image into decoded tracks. Returns false on any structural or CRC error. */
bool parse(const uint8_t *data, size_t size, image &out);
bool parse(const uint8_t *data, size_t size, image &out,
	const parse_options &options);

/* Raw cell access for external tools: copies the decoded bit-cells of one
 * track (0/1, plus 2 = weak/flaky), the per-cylinder geometry and the read
 * overlap position.  Returns false when the track is not in the image. */
bool track_cells(const image &img, int track, std::vector<uint8_t> &cells,
	int &cylinders, int &heads, int &overlap);

/* Minimal WD1772-compatible FDC used by the native backend. */
struct fdc_state;
struct fdc_ops {
	void (*irq)(void *ctx, int state);
	void (*drq)(void *ctx, int state);
	void *ctx;
};

fdc_state *fdc_create(void);
void fdc_free(fdc_state *f);
void fdc_set_ops(fdc_state *f, const fdc_ops *ops);
void fdc_set_media(fdc_state *f, int drive, image *img);
void fdc_select(fdc_state *f, int drive, int side);
void fdc_reset(fdc_state *f, int cold);
void fdc_write(fdc_state *f, int reg, uint8_t v);
uint8_t fdc_read(fdc_state *f, int reg);
void fdc_emulate(fdc_state *f, uint64_t cycles);
void fdc_status(fdc_state *f, uint8_t *cmd, uint8_t *head, uint8_t *track,
	uint8_t *sector, uint8_t *side);
bool fdc_take_dirty(fdc_state *f, int &drive, int &track);
void fdc_set_drive_enabled(fdc_state *f, int drive, int on);
void fdc_set_double_sided(fdc_state *f, int drive, int on);

} // namespace ipf_own

#endif
