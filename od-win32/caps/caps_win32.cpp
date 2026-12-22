#include "sysconfig.h"
#include "sysdeps.h"

#ifdef CAPS

#include "caps_win32.h"
#include "zfile.h"
#include "gui.h"
#include "uae.h"
#ifdef FSUAE
#include "uae/fs.h"
#endif

#include "ipf.h"

/*
 * Adapter between the WinUAE CAPS facade and libipf.  libipf keeps IPF images
 * immutable and stores all modifications in a side-car delta file next to the
 * original image.
 */

#define CAPS_TRACKTIMING 0

static bool caps_loaded[IPF_MAX_DRIVES];
static bool caps_notified;

static void caps_delta_path(struct zfile *zf, int drv, char *out, size_t outlen)
{
	TCHAR *name = zf ? zfile_getoriginalname(zf) : NULL;
	if (!name || !name[0])
		name = zf ? zfile_getname(zf) : NULL;
	if (!name || !name[0]) {
		out[0] = 0;
		return;
	}
	snprintf(out, outlen, "%s.delta", name);
}

int caps_init(void)
{
	if (ipf_init())
		return 1;
#ifdef FSUAE
	uae_fs_caps_open_failed(false);
#endif
	if (!caps_notified)
		notify_user(NUMSG_NOCAPS);
	caps_notified = true;
	return 0;
}

void caps_unloadimage(int drv)
{
	if (drv < 0 || drv >= IPF_MAX_DRIVES || !caps_loaded[drv])
		return;
	ipf_disable_writes(drv);
	ipf_eject(drv);
	caps_loaded[drv] = false;
}

int caps_loadimage(struct zfile *zf, int drv, int *num_tracks)
{
	uae_u8 *buf;
	int len, type, ret;
	char delta[MAX_DPATH];

	if (drv < 0 || drv >= IPF_MAX_DRIVES)
		return 0;
	if (!caps_init())
		return 0;

	caps_unloadimage(drv);

	zfile_fseek(zf, 0, SEEK_END);
	len = zfile_ftell32(zf);
	zfile_fseek(zf, 0, SEEK_SET);
	if (len <= 0)
		return 0;

	buf = xmalloc(uae_u8, len);
	if (!buf)
		return 0;
	if (zfile_fread(buf, len, 1, zf) == 0) {
		xfree(buf);
		return 0;
	}

	/* Reject image types libipf cannot use before copying it. */
	type = ipf_load_image(drv, buf, len);
	xfree(buf);

	if (type < 0) {
		if (type == IPF_IMAGE_UNSUPPORTED) {
#ifdef FSUAE
			uae_fs_caps_open_failed(true);
#endif
			if (!caps_notified)
				notify_user(NUMSG_OLDCAPS);
		}
		caps_notified = true;
		write_log(_T("caps: unsupported image type %d\n"), type);
		return 0;
	}

	caps_delta_path(zf, drv, delta, sizeof delta);
	if (delta[0])
		ipf_enable_writes(drv, delta);

	*num_tracks = ipf_image_tracks(drv);
	caps_loaded[drv] = true;
	write_log(_T("caps: loaded image for drive %d (%d tracks)\n"), drv, *num_tracks);
	return 1;
}

static void mfmcopy(uae_u16 *mfm, const uae_u8 *data, int len)
{
	int memlen = (len + 7) / 8;
	for (int i = 0; i < memlen; i += 2) {
		if (i + 1 < memlen)
			*mfm++ = (data[i] << 8) + data[i + 1];
		else
			*mfm++ = (data[i] << 8);
	}
}

int caps_loadrevolution(uae_u16 *mfmbuf, uae_u16 *tracktiming, int drv,
	int track, int *tracklength, int *nextrev, bool track_access_done)
{
	uint16_t timing[65536];
	int len = 0, next = 0;

	memset(timing, 0, sizeof timing);
	if (drv < 0 || drv >= IPF_MAX_DRIVES || !caps_loaded[drv])
		return 0;
	if (!ipf_load_revolution(drv, track, (uint16_t *)mfmbuf, timing, &len,
		&next, track_access_done))
		return 0;

	*tracklength = len;
	if (nextrev)
		*nextrev = next;
	return 1;
}

int caps_loadtrack(uae_u16 *mfmbuf, uae_u16 *tracktiming, int drv, int track,
	int *tracklength, int *multirev, int *gapoffset, int *nextrev, bool sametrack)
{
	uint16_t timing[65536];
	int len = 0, mr = 0, gap = -1, next = 0;

	memset(timing, 0, sizeof timing);
	if (drv < 0 || drv >= IPF_MAX_DRIVES || !caps_loaded[drv])
		return 0;
	if (!ipf_load_track(drv, track, (uint16_t *)mfmbuf, timing, &len, &mr,
		&gap, &next, sametrack))
		return 0;

	*tracklength = len;
	*multirev = mr;
	*gapoffset = gap;
	if (nextrev)
		*nextrev = next;
	return 1;
}

/* Persist a written track into the delta file. */
void caps_savetrack(uae_u16 *mfmbuf, uae_u16 *tracktiming, int drv, int track, int tracklen)
{
	if (drv < 0 || drv >= IPF_MAX_DRIVES || !caps_loaded[drv])
		return;
	ipf_save_track(drv, track, (uint16_t *)mfmbuf,
		(uint16_t *)tracktiming, tracklen);
}

#endif /* CAPS */
