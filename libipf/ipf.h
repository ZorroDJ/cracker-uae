#ifndef LIBIPF_IPF_H
#define LIBIPF_IPF_H

/*
 * libipf - detached IPF (Interchangeable Preservation Format) support library.
 *
 * The library wraps the CAPS decoder (vendored from the SPS/KryoFlux
 * SPStudio sources) behind a small, emulator agnostic C API.  IPF images are
 * treated as immutable: writes are accumulated in a side-car "delta" file so
 * the original preservation image is never modified.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IPF_MAX_DRIVES 4
#define IPF_MAX_TRACKS 512

enum ipf_image_type {
	IPF_IMAGE_ERROR = -2,
	IPF_IMAGE_NONE = -1,
	IPF_IMAGE_OK = 0,
	IPF_IMAGE_UNSUPPORTED
};

/* FDC register indices, matching the WD1772 register layout. */
enum ipf_fdc_reg {
	IPF_FDC_REG_COMMAND = 0,
	IPF_FDC_REG_TRACK = 1,
	IPF_FDC_REG_SECTOR = 2,
	IPF_FDC_REG_DATA = 3
};

typedef void (*ipf_irq_fn)(void *ctx, int state);
typedef void (*ipf_drq_fn)(void *ctx, int state);
typedef void (*ipf_track_fn)(void *ctx, int drive);

struct ipf_callbacks {
	ipf_irq_fn irq;
	ipf_drq_fn drq;
	ipf_track_fn track;
	void *ctx;
};

/* Lifecycle. */
int ipf_init(void);
void ipf_exit(void);

/* FDC emulation callbacks + clock. Cycles are in FDC clock ticks (8 MHz). */
void ipf_set_callbacks(const struct ipf_callbacks *cb);

/* Load/eject an image. The buffer is copied and may be released on return. */
int ipf_load_image(int drive, const uint8_t *buffer, size_t length);
int ipf_load_image_file(int drive, const char *path);
void ipf_eject(int drive);
int ipf_image_present(int drive);
int ipf_image_type(int drive);
int ipf_image_tracks(int drive);

/* Delta (write) support. Returns 0 on success. */
int ipf_enable_writes(int drive, const char *delta_path);
int ipf_disable_writes(int drive);
int ipf_writes_enabled(int drive);
int ipf_discard_delta(int drive);

/*
 * Raw track access used by emulators that decode MFM themselves.
 * On success *tracklen receives the number of encoded MFM bytes (or bits when
 * IPF_LOCK_TRKBIT is used). The buffer receives big-endian packed MFM bytes,
 * matching the byte stream used by the CAPS track API.
 */
int ipf_load_track(int drive, int track, uint16_t *mfmbuf,
	uint16_t *timing, int *tracklen, int *multirev, int *gapoffset,
	int *nextrev, int sametrack);
int ipf_load_revolution(int drive, int track, uint16_t *mfmbuf,
	uint16_t *timing, int *tracklen, int *nextrev, int track_access_done);

/* Persist a modified track to the delta file. */
int ipf_save_track(int drive, int track, const uint16_t *mfmbuf,
	const uint16_t *timing, int tracklen);

/* Raw bit-cell access for external analysis tools (undisk ipf2adf, ...).
 * cells[] receives one byte per MFM cell: 0 or 1, 2 = weak/flaky.
 * *cylinders and *heads receive the disk geometry; *overlap the read
 * splice position (-1 when unknown).  Returns 0 on success. */
struct ipf_cells {
	uint8_t *cells;
	size_t cell_count;
	int cylinders;
	int heads;
	int overlap;
};
int ipf_track_cells(int drive, int track, struct ipf_cells *out);

/* Returns non-zero once ipf_init() has completed. */
int ipf_caps_init_done(void);

/* FDC emulator (complete WD1772 model). */
void ipf_fdc_set_drive_enabled(int drive, int enabled);
void ipf_fdc_set_double_sided(int drive, int double_sided);
void ipf_fdc_select(int drive, int side);
void ipf_fdc_reset(int cold);
void ipf_fdc_reset_soft(void);
void ipf_fdc_write_reg(int reg, uint8_t value);
uint8_t ipf_fdc_read_reg(int reg);
uint8_t ipf_fdc_read_reg_raw(int reg);
void ipf_fdc_write_reg_raw(int reg, uint8_t value);
void ipf_fdc_emulate(uint64_t cycles);
void ipf_fdc_status(uint8_t *command, uint8_t *head, uint8_t *track,
	uint8_t *sector, uint8_t *side);

#ifdef __cplusplus
}
#endif

#endif /* LIBIPF_IPF_H */
