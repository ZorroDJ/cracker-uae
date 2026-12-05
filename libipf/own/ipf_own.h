#ifndef LIBIPF_OWN_H
#define LIBIPF_OWN_H

#include <cstdint>
#include <map>
#include <vector>

namespace ipf_own {

struct track {
	std::vector<uint8_t> cells;   // per cell: 0, 1, 2 = weak
	std::vector<uint32_t> timing; // per cell timing (ns)
	int bitlen = 0;
	int overlap = -1;
	bool weak = false;
	bool variant = false;
};

struct image {
	std::map<int, track> tracks;
	int min_cyl = 0, max_cyl = 0, min_head = 0, max_head = 0;
};

/* Parse a complete IPF image into decoded tracks. Returns false on any structural or CRC error. */
bool parse(const uint8_t *data, size_t size, image &out);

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
