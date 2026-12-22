/*
 * libipf - detached IPF support library.
 *
 * Native IPF decoder: images are immutable, writes go to a side-car delta
 * file which is consulted before the original image when a track is
 * requested.
 */

#include "ipf.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "own/ipf_own.h"

namespace {

struct delta_track {
	std::vector<uint8_t> data;
	std::vector<uint32_t> timing;
	int bitlen;
};

struct drive_state {
	int image_type = IPF_IMAGE_NONE;
	std::vector<uint8_t> buffer;
	std::map<int, delta_track> delta;
	char *delta_path = nullptr;
	bool writes = false;
	bool own_ok = false;
	std::vector<uint16_t> leak_timing;
	std::vector<uint8_t> parsed; /* scratch for ipf_own::parse */
	ipf_own::image *own = nullptr;
};

drive_state drives[IPF_MAX_DRIVES];
bool lib_initialized;
bool own_enabled = true;
struct ipf_callbacks callbacks;

/* optional vendored reference backend (IPF_BACKEND=vendor) */
static bool vendor_init(void);
static void vendor_exit(void);
static int vendor_load_image(int drive, const uint8_t *b, size_t n);
static void vendor_eject(int drive);
static int vendor_load_track(int drive, int track, uint16_t *mfmbuf,
	uint16_t *timing, int *tracklen, int *multirev, int *gapoffset,
	int *nextrev, int sametrack);
static int vendor_load_revolution(int drive, int track, uint16_t *mfmbuf,
	uint16_t *timing, int *tracklen, int *nextrev, int track_access_done);
static int vendor_save_track(int drive, int track, const uint16_t *mfmbuf,
	const uint16_t *timing, int tracklen);

ipf_own::fdc_state *own_fdc;

void own_irq_bridge(void *, int s) { if (callbacks.irq) callbacks.irq(callbacks.ctx, s); }
void own_drq_bridge(void *, int s) { if (callbacks.drq) callbacks.drq(callbacks.ctx, s); }

void ensure_own_fdc()
{
	if (own_fdc)
		return;
	own_fdc = ipf_own::fdc_create();
	ipf_own::fdc_ops ops = { own_irq_bridge, own_drq_bridge, nullptr };
	ipf_own::fdc_set_ops(own_fdc, &ops);
}

void put_le32(std::vector<uint8_t> &v, uint32_t x)
{
	v.push_back((uint8_t)x);
	v.push_back((uint8_t)(x >> 8));
	v.push_back((uint8_t)(x >> 16));
	v.push_back((uint8_t)(x >> 24));
}

uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool write_delta(drive_state &d)
{
	if (!d.delta_path)
		return false;

	std::vector<uint8_t> out;
	const char magic[8] = { 'I', 'P', 'F', 'D', 'E', 'L', 'T', 'A' };
	out.insert(out.end(), magic, magic + 8);
	put_le32(out, 1);
	put_le32(out, (uint32_t)d.delta.size());

	for (auto &e : d.delta) {
		put_le32(out, (uint32_t)e.first);
		put_le32(out, (uint32_t)e.second.bitlen);
		put_le32(out, (uint32_t)e.second.data.size());
		out.insert(out.end(), e.second.data.begin(), e.second.data.end());
		put_le32(out, (uint32_t)e.second.timing.size());
		for (uint32_t t : e.second.timing)
			put_le32(out, t);
	}

	char tmp[4096];
	if (snprintf(tmp, sizeof tmp, "%s.tmp", d.delta_path) >= (int)sizeof tmp)
		return false;

	FILE *f = fopen(tmp, "wb");
	if (!f)
		return false;
	size_t written = fwrite(out.data(), 1, out.size(), f);
	bool ok = written == out.size() && fclose(f) == 0;
	if (!ok)
		return false;
	return rename(tmp, d.delta_path) == 0;
}

bool read_delta(drive_state &d)
{
	if (!d.delta_path)
		return false;

	FILE *f = fopen(d.delta_path, "rb");
	if (!f)
		return true;

	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (len < 16) {
		fclose(f);
		return true;
	}

	std::vector<uint8_t> in((size_t)len);
	bool ok = fread(in.data(), 1, in.size(), f) == in.size();
	fclose(f);
	if (!ok || memcmp(in.data(), "IPFDELTA", 8) != 0 || get_le32(in.data() + 8) != 1)
		return false;

	size_t pos = 12;
	uint32_t count = get_le32(in.data() + pos);
	pos += 4;

	for (uint32_t i = 0; i < count && pos + 12 <= in.size(); i++) {
		int track = (int)get_le32(in.data() + pos);
		pos += 4;
		delta_track dt;
		dt.bitlen = (int)get_le32(in.data() + pos);
		pos += 4;
		uint32_t dlen = get_le32(in.data() + pos);
		pos += 4;
		if (dlen > in.size() - pos)
			break;
		dt.data.assign(in.begin() + pos, in.begin() + pos + dlen);
		pos += dlen;
		if (pos + 4 > in.size())
			break;
		uint32_t tlen = get_le32(in.data() + pos);
		pos += 4;
		if (tlen > (in.size() - pos) / 4)
			break;
		dt.timing.resize(tlen);
		for (uint32_t t = 0; t < tlen; t++) {
			dt.timing[t] = get_le32(in.data() + pos);
			pos += 4;
		}
		d.delta[track] = std::move(dt);
	}

	return true;
}

void mfmcopy(uint16_t *mfm, const uint8_t *data, int len)
{
	int memlen = (len + 7) / 8;
	for (int i = 0; i < memlen; i += 2) {
		if (i + 1 < memlen)
			*mfm++ = (uint16_t)((data[i] << 8) + data[i + 1]);
		else
			*mfm++ = (uint16_t)(data[i] << 8);
	}
}

void mfmunpack(uint8_t *data, const uint16_t *mfm, int len)
{
	int memlen = (len + 7) / 8;
	for (int i = 0; i < memlen; i++) {
		if (i & 1)
			data[i] = (uint8_t)(mfm[i >> 1] & 0xff);
		else
			data[i] = (uint8_t)(mfm[i >> 1] >> 8);
	}
}

uint32_t rng_state = 0x12345678;

uint32_t ipf_rand()
{
	uint32_t x = rng_state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rng_state = x;
	return x;
}

int save_track_raw(int drive, int track, const uint8_t *data, int len,
	const uint32_t *timing, int timelen)
{
	drive_state &d = drives[drive];
	delta_track &dt = d.delta[track];
	dt.bitlen = len * 8;
	dt.data.assign(data, data + len);
	if (timing && timelen > 0)
		dt.timing.assign(timing, timing + timelen);
	else
		dt.timing.clear();
	if (d.writes)
		write_delta(d);
	return 0;
}

} // namespace

extern "C" {

int ipf_init(void)
{
	if (lib_initialized)
		return 1;
	const char *backend = getenv("IPF_BACKEND");
	bool vendor = backend && !strcmp(backend, "vendor");
	if (vendor && !vendor_init()) {
		/* fall back to the native decoder */
		vendor = false;
	}
	own_enabled = !vendor;
	lib_initialized = true;
	return 1;
}

void ipf_exit(void)
{
	for (int i = 0; i < IPF_MAX_DRIVES; i++)
		ipf_eject(i);
	if (own_fdc) {
		ipf_own::fdc_free(own_fdc);
		own_fdc = nullptr;
	}
	if (!own_enabled)
		vendor_exit();
	lib_initialized = false;
}

void ipf_set_callbacks(const struct ipf_callbacks *cb)
{
	if (cb)
		callbacks = *cb;
	else
		memset(&callbacks, 0, sizeof callbacks);
}

int ipf_load_image(int drive, const uint8_t *buffer, size_t length)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES || !buffer || !length)
		return IPF_IMAGE_ERROR;
	if (length < 12 || memcmp(buffer, "CAPS", 4) != 0)
		return IPF_IMAGE_UNSUPPORTED;

	if (!own_enabled)
		return vendor_load_image(drive, buffer, length);

	drive_state &d = drives[drive];
	ipf_eject(drive);
	d.buffer.assign(buffer, buffer + length);

	d.parsed.assign(buffer, buffer + length);
	d.own = new ipf_own::image;
	if (!ipf_own::parse(d.parsed.data(), d.parsed.size(), *d.own)) {
		delete d.own;
		d.own = nullptr;
		d.parsed.clear();
		d.buffer.clear();
		return IPF_IMAGE_ERROR;
	}

	d.image_type = IPF_IMAGE_OK;
	d.own_ok = true;
	ensure_own_fdc();
	ipf_own::fdc_set_media(own_fdc, drive, d.own);
	return IPF_IMAGE_OK;
}

int ipf_load_image_file(int drive, const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return IPF_IMAGE_ERROR;
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (len <= 0) {
		fclose(f);
		return IPF_IMAGE_ERROR;
	}
	std::vector<uint8_t> buf((size_t)len);
	bool ok = fread(buf.data(), 1, buf.size(), f) == buf.size();
	fclose(f);
	if (!ok)
		return IPF_IMAGE_ERROR;
	return ipf_load_image(drive, buf.data(), buf.size());
}

void ipf_eject(int drive)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES)
		return;
	if (!own_enabled)
		return vendor_eject(drive);
	drive_state &d = drives[drive];

	if (own_fdc)
		ipf_own::fdc_set_media(own_fdc, drive, nullptr);
	delete d.own;
	d.own = nullptr;
	d.own_ok = false;
	d.leak_timing.clear();
	d.buffer.clear();
	d.parsed.clear();
	d.delta.clear();
	free(d.delta_path);
	d.delta_path = nullptr;
	d.writes = false;
	d.image_type = IPF_IMAGE_NONE;
}

int ipf_image_present(int drive)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES)
		return 0;
	return drives[drive].own_ok;
}

int ipf_image_type(int drive)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES)
		return IPF_IMAGE_NONE;
	return drives[drive].image_type;
}

int ipf_image_tracks(int drive)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES || !drives[drive].own_ok || !drives[drive].own)
		return 0;
	return (int)drives[drive].own->tracks.size();
}

int ipf_enable_writes(int drive, const char *delta_path)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES || !delta_path)
		return -1;

	drive_state &d = drives[drive];
	ipf_disable_writes(drive);
	d.delta_path = strdup(delta_path);
	if (!d.delta_path)
		return -1;
	d.writes = true;
	if (!read_delta(d))
		d.delta.clear();
	return 0;
}

int ipf_disable_writes(int drive)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES)
		return -1;
	drive_state &d = drives[drive];
	if (d.writes)
		write_delta(d);
	d.writes = false;
	free(d.delta_path);
	d.delta_path = nullptr;
	return 0;
}

int ipf_writes_enabled(int drive)
{
	return drive >= 0 && drive < IPF_MAX_DRIVES && drives[drive].writes;
}

int ipf_discard_delta(int drive)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES)
		return -1;
	drive_state &d = drives[drive];
	d.delta.clear();
	if (d.delta_path)
		remove(d.delta_path);
	return 0;
}

static int own_fill_track(drive_state &d, int track, uint16_t *mfmbuf,
	uint16_t *timing, int *tracklen, int *multirev, int *gapoffset, int *nextrev)
{
	if (!d.own_ok || !d.own)
		return 0;
	auto it = d.own->tracks.find(track);
	if (it == d.own->tracks.end())
		return 0;
	ipf_own::track &t = it->second;
	bool hasvar = t.variant;
	
	int bytes = (t.bitlen + 7) / 8;
	int words = (bytes + 1) / 2;
	if (mfmbuf)
		memset(mfmbuf, 0, (size_t)words * 2);
	if (timing)
		memset(timing, 0, (size_t)bytes * sizeof(uint16_t));
	for (int i = 0; i < t.bitlen; i++) {
		uint8_t cell = t.cells[i];
		if (cell == 2)
			cell = (uint8_t)(ipf_rand() & 1);
		if (cell && mfmbuf)
			mfmbuf[i >> 4] |= (uint16_t)(0x8000 >> ((i & 15)));
		if (timing && (i & 7) == 0) {
			uint32_t sum = 0;
			for (int k = 0; k < 8 && i + k < t.bitlen; k++)
				sum += t.timing[i + k];
			if (hasvar)
				timing[i >> 3] = (uint16_t)sum;
			else if ((size_t)(i >> 3) < d.leak_timing.size())
				timing[i >> 3] = d.leak_timing[i >> 3];
		}
	}
	if (hasvar && timing) {
		int tb = (t.bitlen + 7) / 8;
		if (tb > 0 && t.weak)
			timing[tb - 1] = 0;
		d.leak_timing.assign(timing, timing + tb);
	}
	*tracklen = t.bitlen;
	if (multirev)
		*multirev = t.weak ? 1 : 0;
	if (gapoffset)
		*gapoffset = t.overlap;
	if (nextrev)
		*nextrev = 0;
	return 1;
}

int ipf_load_track(int drive, int track, uint16_t *mfmbuf, uint16_t *timing,
	int *tracklen, int *multirev, int *gapoffset, int *nextrev, int sametrack)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES || !drives[drive].buffer.size())
		return 0;
	if (track < 0 || track >= IPF_MAX_TRACKS)
		return 0;

	(void)sametrack;
	drive_state &d = drives[drive];

	if (!own_enabled)
		return vendor_load_track(drive, track, mfmbuf, timing, tracklen,
			multirev, gapoffset, nextrev, sametrack);

	auto it = d.delta.find(track);
	if (it != d.delta.end()) {
		if (mfmbuf)
			mfmcopy(mfmbuf, it->second.data.data(), it->second.bitlen);
		if (timing && !it->second.timing.empty())
			for (size_t i = 0; i < it->second.timing.size(); i++)
				timing[i] = (uint16_t)it->second.timing[i];
		*tracklen = it->second.bitlen;
		if (multirev)
			*multirev = 0;
		if (gapoffset)
			*gapoffset = -1;
		if (nextrev)
			*nextrev = 0;
		return 1;
	}

	return own_fill_track(d, track, mfmbuf, timing, tracklen, multirev,
		gapoffset, nextrev);
}

int ipf_load_revolution(int drive, int track, uint16_t *mfmbuf, uint16_t *timing,
	int *tracklen, int *nextrev, int track_access_done)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES || !drives[drive].buffer.size())
		return 0;
	if (track < 0 || track >= IPF_MAX_TRACKS)
		return 0;

	(void)track_access_done;
	drive_state &d = drives[drive];
	if (!own_enabled)
		return vendor_load_revolution(drive, track, mfmbuf, timing, tracklen,
			nextrev, track_access_done);
	auto it = d.delta.find(track);
	if (it != d.delta.end()) {
		mfmcopy(mfmbuf, it->second.data.data(), it->second.bitlen);
		if (timing && !it->second.timing.empty())
			for (size_t i = 0; i < it->second.timing.size(); i++)
				timing[i] = (uint16_t)it->second.timing[i];
		*tracklen = it->second.bitlen;
		if (nextrev)
			*nextrev = 0;
		return 1;
	}

	int mr = 0, gap = -1, nr = 0;
	return own_fill_track(d, track, mfmbuf, timing, tracklen, &mr, &gap, &nr);
}

int ipf_save_track(int drive, int track, const uint16_t *mfmbuf,
	const uint16_t *timing, int tracklen)
{
	if (!own_enabled)
		return vendor_save_track(drive, track, mfmbuf, timing, tracklen);
	if (drive < 0 || drive >= IPF_MAX_DRIVES || !mfmbuf || tracklen <= 0)
		return -1;
	if (track < 0 || track >= IPF_MAX_TRACKS)
		return -1;

	int len = (tracklen + 7) / 8;
	std::vector<uint8_t> data((size_t)len);
	mfmunpack(data.data(), mfmbuf, tracklen);
	std::vector<uint32_t> tim;
	if (timing) {
		tim.resize((size_t)len);
		for (int i = 0; i < len; i++)
			tim[i] = timing[i];
	}
	return save_track_raw(drive, track, data.data(), len,
		tim.empty() ? nullptr : tim.data(), (int)tim.size());
}

int ipf_track_cells(int drive, int track, struct ipf_cells *out)
{
	if (!out || drive < 0 || drive >= IPF_MAX_DRIVES)
		return -1;
	drive_state &d = drives[drive];
	if (!d.own_ok || !d.own)
		return -1;
	std::vector<uint8_t> cells;
	int cylinders = 0, heads = 0, overlap = -1;
	if (!ipf_own::track_cells(*d.own, track, cells, cylinders, heads, overlap))
		return -1;
	out->cells = (uint8_t *)malloc(cells.size() ? cells.size() : 1);
	if (!out->cells)
		return -1;
	memcpy(out->cells, cells.data(), cells.size());
	out->cell_count = cells.size();
	out->cylinders = cylinders;
	out->heads = heads;
	out->overlap = overlap;
	return 0;
}

int ipf_caps_init_done(void)
{
	return lib_initialized;
}

/* ---- FDC -------------------------------------------------------------- */

void ipf_fdc_set_drive_enabled(int drive, int enabled)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES)
		return;
	ensure_own_fdc();
	ipf_own::fdc_set_drive_enabled(own_fdc, drive, enabled);
}

void ipf_fdc_set_double_sided(int drive, int double_sided)
{
	if (drive < 0 || drive >= IPF_MAX_DRIVES)
		return;
	ensure_own_fdc();
	ipf_own::fdc_set_double_sided(own_fdc, drive, double_sided);
}

void ipf_fdc_select(int drive, int side)
{
	ensure_own_fdc();
	ipf_own::fdc_select(own_fdc, drive, side);
}

void ipf_fdc_reset(int cold)
{
	ensure_own_fdc();
	ipf_own::fdc_reset(own_fdc, cold);
}

void ipf_fdc_reset_soft(void)
{
	ensure_own_fdc();
	ipf_own::fdc_reset(own_fdc, 0);
}

void ipf_fdc_write_reg(int reg, uint8_t value)
{
	ensure_own_fdc();
	ipf_own::fdc_write(own_fdc, reg, value);
}

uint8_t ipf_fdc_read_reg(int reg)
{
	ensure_own_fdc();
	return ipf_own::fdc_read(own_fdc, reg);
}

uint8_t ipf_fdc_read_reg_raw(int reg)
{
	if (!own_fdc)
		return 0;
	return ipf_own::fdc_read(own_fdc, reg);
}

void ipf_fdc_write_reg_raw(int reg, uint8_t value)
{
	if (!own_fdc)
		return;
	ipf_own::fdc_write(own_fdc, reg, value);
}

void ipf_fdc_emulate(uint64_t cycles)
{
	ensure_own_fdc();
	ipf_own::fdc_emulate(own_fdc, cycles);
	int drv, trk;
	while (ipf_own::fdc_take_dirty(own_fdc, drv, trk)) {
		if (drv < 0 || drv >= IPF_MAX_DRIVES || !drives[drv].own)
			continue;
		auto it = drives[drv].own->tracks.find(trk);
		if (it == drives[drv].own->tracks.end())
			continue;
		int bytes = (it->second.bitlen + 7) / 8;
		std::vector<uint8_t> data((size_t)bytes);
		for (int i = 0; i < it->second.bitlen; i++)
			if (it->second.cells[i])
				data[i >> 3] |= (uint8_t)(0x80 >> (i & 7));
		save_track_raw(drv, trk, data.data(), bytes, nullptr, 0);
	}
}

void ipf_fdc_status(uint8_t *command, uint8_t *head, uint8_t *track,
	uint8_t *sector, uint8_t *side)
{
	if (!own_fdc)
		return;
	ipf_own::fdc_status(own_fdc, command, head, track, sector, side);
}

} // extern "C"


/* ---- optional vendored reference backend (CAPS) ------------------------ */

#ifdef HAVE_CAPS_REFERENCE
#ifndef __cdecl
#define __cdecl
#endif
#include "CapsLibAll.h"
#include "CapsFDC.h"

namespace {

/* match the forward declarations made in the file-top anonymous namespace */

struct vend_delta_track {
	std::vector<uint8_t> data;
	std::vector<uint32_t> timing;
	int bitlen;
};

struct vend_state {
	bool caps_ok = false;
	int32_t image = -1;
	std::map<int, vend_delta_track> delta;
};

vend_state vs;

const uint32_t caps_flags = DI_LOCK_DENVAR | DI_LOCK_DENNOISE | DI_LOCK_NOISE |
	DI_LOCK_UPDATEFD | DI_LOCK_TYPE | DI_LOCK_OVLBIT;

void vend_mfmcopy(uint16_t *mfm, const uint8_t *data, int len)
{
	int memlen = (len + 7) / 8;
	for (int i = 0; i < memlen; i += 2) {
		if (i + 1 < memlen)
			*mfm++ = (uint16_t)((data[i] << 8) + data[i + 1]);
		else
			*mfm++ = (uint16_t)(data[i] << 8);
	}
}

void vend_mfmunpack(uint8_t *data, const uint16_t *mfm, int len)
{
	int memlen = (len + 7) / 8;
	for (int i = 0; i < memlen; i++) {
		if (i & 1)
			data[i] = (uint8_t)(mfm[i >> 1] & 0xff);
		else
			data[i] = (uint8_t)(mfm[i >> 1] >> 8);
	}
}

} // namespace

namespace {

static bool vendor_init(void)
{
	if (vs.caps_ok)
		return true;
	if (CAPSInit() != imgeOk)
		return false;
	vs.caps_ok = true;
	return true;
}

static void vendor_exit(void)
{
	if (vs.image >= 0) {
		CAPSUnlockAllTracks(vs.image);
		CAPSUnlockImage(vs.image);
		CAPSRemImage(vs.image);
		vs.image = -1;
	}
	if (vs.caps_ok) {
		CAPSExit();
		vs.caps_ok = false;
	}
}

static int vendor_load_image(int drive, const uint8_t *buffer, size_t length)
{
	(void)drive;
	if (vs.image >= 0) {
		CAPSUnlockAllTracks(vs.image);
		CAPSUnlockImage(vs.image);
		CAPSRemImage(vs.image);
		vs.image = -1;
	}
	int32_t id = CAPSAddImage();
	if (id < 0)
		return IPF_IMAGE_ERROR;
	if (CAPSLockImageMemory(id, const_cast<uint8_t *>(buffer), (uint32_t)length,
		DI_LOCK_MEMREF) != imgeOk) {
		CAPSRemImage(id);
		return IPF_IMAGE_ERROR;
	}
	if (CAPSLoadImage(id, DI_LOCK_DENALT | DI_LOCK_DENVAR | DI_LOCK_UPDATEFD) != imgeOk) {
		CAPSUnlockImage(id);
		CAPSRemImage(id);
		return IPF_IMAGE_ERROR;
	}
	vs.image = id;
	vs.delta.clear();
	return IPF_IMAGE_OK;
}

static void vendor_eject(int drive)
{
	(void)drive;
	if (vs.image >= 0) {
		CAPSUnlockAllTracks(vs.image);
		CAPSUnlockImage(vs.image);
		CAPSRemImage(vs.image);
		vs.image = -1;
	}
	vs.delta.clear();
}

static int vendor_load_track(int drive, int track, uint16_t *mfmbuf,
	uint16_t *timing, int *tracklen, int *multirev, int *gapoffset,
	int *nextrev, int sametrack)
{
	(void)drive;
	if (vs.image < 0)
		return 0;

	auto it = vs.delta.find(track);
	if (it != vs.delta.end()) {
		vend_mfmcopy(mfmbuf, it->second.data.data(), it->second.bitlen);
		if (timing && !it->second.timing.empty())
			for (size_t i = 0; i < it->second.timing.size(); i++)
				timing[i] = (uint16_t)it->second.timing[i];
		*tracklen = it->second.bitlen;
		if (multirev)
			*multirev = 0;
		if (gapoffset)
			*gapoffset = -1;
		if (nextrev)
			*nextrev = 0;
		return 1;
	}

	CAPSSetRevolution(vs.image, sametrack && nextrev ? (uint32_t)*nextrev : 0);

	struct CapsTrackInfoT2 ci;
	memset(&ci, 0, sizeof ci);
	uint32_t flags = caps_flags | DI_LOCK_TRKBIT | DI_LOCK_OVLBIT;
	flags |= DI_LOCK_SETWSEED;
	ci.type = 2;
	ci.wseed = (uint32_t)(ci.trackbuf ? (uintptr_t)ci.trackbuf : 0x1234567u) ^ (uint32_t)track;
	if (CAPSLockTrack((PCAPSTRACKINFO)&ci, vs.image, track / 2, track & 1,
		flags) != imgeOk)
		return 0;

	if (multirev)
		*multirev = (ci.type & CTIT_FLAG_FLAKEY) ? 1 : 0;
	int len = (int)ci.tracklen;
	*tracklen = len;
	if (gapoffset)
		*gapoffset = ci.overlap >= 0 ? ci.overlap : -1;
	vend_mfmcopy(mfmbuf, ci.trackbuf, len);
	if (ci.timelen > 0 && timing) {
		for (uint32_t i = 0; i < ci.timelen; i++)
			timing[i] = (uint16_t)ci.timebuf[i];
	}
	if (nextrev) {
		CapsRevolutionInfo ri;
		*nextrev = 0;
		CAPSGetInfo(&ri, vs.image, track / 2, track & 1, cgiitRevolution, 0);
		if (sametrack && ri.max > 0)
			*nextrev = ri.next;
	}
	return 1;
}

static int vendor_load_revolution(int drive, int track, uint16_t *mfmbuf,
	uint16_t *timing, int *tracklen, int *nextrev, int track_access_done)
{
	(void)drive;
	(void)track_access_done;
	if (vs.image < 0)
		return 0;

	auto it = vs.delta.find(track);
	if (it != vs.delta.end()) {
		vend_mfmcopy(mfmbuf, it->second.data.data(), it->second.bitlen);
		if (timing && !it->second.timing.empty())
			for (size_t i = 0; i < it->second.timing.size(); i++)
				timing[i] = (uint16_t)it->second.timing[i];
		*tracklen = it->second.bitlen;
		if (nextrev)
			*nextrev = 0;
		return 1;
	}

	struct CapsTrackInfoT2 ci;
	memset(&ci, 0, sizeof ci);
	if (CAPSLockTrack((PCAPSTRACKINFO)&ci, vs.image, track / 2, track & 1,
		caps_flags | DI_LOCK_TRKBIT | DI_LOCK_OVLBIT) != imgeOk)
		return 0;
	int len = (int)ci.tracklen;
	*tracklen = len;
	vend_mfmcopy(mfmbuf, ci.trackbuf, len);
	if (ci.timelen > 0 && timing) {
		for (uint32_t i = 0; i < ci.timelen; i++)
			timing[i] = (uint16_t)ci.timebuf[i];
	}
	if (nextrev) {
		CapsRevolutionInfo ri;
		*nextrev = 0;
		CAPSGetInfo(&ri, vs.image, track / 2, track & 1, cgiitRevolution, 0);
		if (ri.max > 0)
			*nextrev = ri.next;
	}
	return 1;
}

/* vendor save: write through to shared delta format */
static int vendor_save_track(int drive, int track, const uint16_t *mfmbuf,
	const uint16_t *timing, int tracklen)
{
	if (vs.image < 0)
		return -1;
	int len = (tracklen + 7) / 8;
	std::vector<uint8_t> data((size_t)len);
	vend_mfmunpack(data.data(), mfmbuf, tracklen);
	vend_delta_track &dt = vs.delta[track];
	dt.bitlen = tracklen;
	dt.data = data;
	dt.timing.assign(timing, timing + len);
	/* persist through the shared delta writer */
	save_track_raw(drive, track, data.data(), len,
		timing ? dt.timing.data() : nullptr, timing ? (int)dt.timing.size() : 0);
	return 0;
}

} /* anonymous namespace */

#else /* HAVE_CAPS_REFERENCE */

namespace {


static bool vendor_init(void) { return false; }
static void vendor_exit(void) {}
static int vendor_load_image(int, const uint8_t *, size_t) { return IPF_IMAGE_ERROR; }
static void vendor_eject(int) {}
static int vendor_load_track(int, int, uint16_t *, uint16_t *, int *, int *, int *, int *, int) { return 0; }
static int vendor_load_revolution(int, int, uint16_t *, uint16_t *, int *, int *, int) { return 0; }
static int vendor_save_track(int, int, const uint16_t *, const uint16_t *, int) { return -1; }

} /* anonymous namespace */

#endif /* HAVE_CAPS_REFERENCE */
