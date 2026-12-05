/*
 * Small native WD1772-style FDC for the native IPF backend.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "ipf_own.h"

#include <cstdio>
#include <cstdlib>


#include <cstring>

#include <vector>


namespace ipf_own {
namespace {

constexpr uint8_t ST0_BUSY = 0x01;
constexpr uint8_t ST0_INDEX = 0x02;
constexpr uint8_t ST0_TR0 = 0x04;
constexpr uint8_t ST0_RNF = 0x10;
constexpr uint8_t ST0_CRC = 0x20;
constexpr uint8_t ST0_WP = 0x40;
constexpr uint8_t ST0_NR = 0x80;

constexpr uint8_t ST1_DRQ = 0x02;
constexpr uint8_t ST1_LOST = 0x04;
constexpr uint8_t ST1_CRC = 0x08;
constexpr uint8_t ST1_RNF = 0x10;
constexpr uint8_t ST1_SU = 0x20;
constexpr uint8_t ST1_WP = 0x40;

enum state { S_IDLE, S_READ, S_WRITE, S_RDADDR, S_RDTRK, S_WRTRK };

struct ent {
	int pos;
	uint8_t val;
	bool sync;
};

} // namespace

struct fdc_drive {
	image *img = nullptr;
	int cyl = 0;
	int side = 0;
	bool enabled = true;
	bool double_sided = true;
};

struct fdc_state {
	fdc_drive d[4];
	int selected = -1;
	uint8_t cmd = 0, trk = 0, sec = 0, dat = 0;
	uint8_t st0 = 0, st1 = 0;
	bool busy = false;
	bool drq = false;
	bool delay = false;
	bool dirty[4] = {};
	int dirtykey[4] = { -1, -1, -1, -1 };
	state st = S_IDLE;
	std::vector<uint8_t> buf;
	size_t idx = 0;
	std::vector<uint8_t> wr;
	uint16_t wr_crc = 0xffff;
	int wr_ctx = 1;
	bool wr_started = false;
	uint64_t time = 0, due = 0;
	fdc_ops ops = {};
};

struct decoded {
	std::vector<ent> e;
	bool weak = false;
	int bitlen = 0;
};

uint16_t crc_ccitt_update(uint16_t crc, uint8_t v)
{
	crc ^= (uint16_t)v << 8;
	for (int i = 0; i < 8; i++)
		crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
	return crc;
}

int cell(const track &t, int i)
{
	if (i < 0 || i >= t.bitlen)
		return 0;
	uint8_t c = t.cells[i];
	return c == 2 ? (rand() & 1) : c;
}

uint16_t word16(const track &t, int p)
{
	uint16_t v = 0;
	for (int i = 0; i < 16; i++)
		v = (uint16_t)((v << 1) | (cell(t, p + i) & 1));
	return v;
}

uint8_t decode_byte(const track &t, int p)
{
	uint8_t v = 0;
	for (int i = 0; i < 8; i++)
		v = (uint8_t)((v << 1) | (cell(t, p + i * 2 + 1) & 1));
	return v;
}

void decode_track(const track &t, decoded &d)
{
	d.bitlen = t.bitlen;
	d.weak = t.weak;
	int p = 0;
	while (p + 16 <= t.bitlen) {
		if (word16(t, p) == 0x4489) {
			d.e.push_back({ p, 0xa1, true });
			p += 16;
			while (p + 16 <= t.bitlen) {
				if (word16(t, p) == 0x4489)
					break;
				d.e.push_back({ p, decode_byte(t, p), false });
				p += 16;
			}
		} else {
			p++;
		}
	}
}

/* Find an ID address mark. target_track/sector < 0 means any. */
bool find_id(const decoded &d, int target_track, int target_sector, size_t from,
	size_t *am_index, size_t *data_from)
{
	for (size_t i = from; i < d.e.size(); i++) {
		if (!d.e[i].sync)
			continue;
		size_t j = i + 1;
		while (j < d.e.size() && d.e[j].sync)
			j++;
		if (j + 5 >= d.e.size())
			continue;
		if (d.e[j].val != 0xfe)
			continue;
		uint8_t tr = d.e[j + 1].val, hd = d.e[j + 2].val;
		uint8_t se = d.e[j + 3].val, ln = d.e[j + 4].val;
		uint16_t crc = 0xffff;
		for (int k = 0; k < 3; k++)
			crc = crc_ccitt_update(crc, 0xa1);
		for (size_t k = j; k <= j + 4; k++)
			crc = crc_ccitt_update(crc, d.e[k].val);
		if ((crc >> 8) != d.e[j + 5].val || (crc & 0xff) != d.e[j + 6].val)
			continue;
		if (target_track >= 0 && tr != target_track)
			continue;
		if (target_sector >= 0 && se != target_sector)
			continue;
		(void)hd; (void)ln;
		*am_index = j;
		if (data_from)
			*data_from = j + 6;
		return true;
	}
	return false;
}

bool find_data_am(const decoded &d, size_t from, size_t *data_index, uint8_t *dam)
{
	for (size_t i = from; i < d.e.size(); i++) {
		if (!d.e[i].sync)
			continue;
		size_t j = i + 1;
		while (j < d.e.size() && d.e[j].sync)
			j++;
		if (j >= d.e.size())
			return false;
		uint8_t v = d.e[j].val;
		if (v == 0xf8 || v == 0xf9 || v == 0xfa || v == 0xfb) {
			*data_index = j;
			*dam = v;
			return true;
		}
	}
	return false;
}

void set_irq(fdc_state *f)
{
	if (f->ops.irq)
		f->ops.irq(f->ops.ctx, 1);
}

void set_drq(fdc_state *f, int on)
{
	f->drq = on != 0;
	if (on)
		f->st1 |= ST1_DRQ;
	else
		f->st1 &= ~ST1_DRQ;
	if (f->ops.drq)
		f->ops.drq(f->ops.ctx, on);
}

void finish(fdc_state *f)
{
	f->busy = false;
	f->st = S_IDLE;
	set_drq(f, 0);
	f->st0 &= ~ST0_BUSY;
	set_irq(f);
}

void fail(fdc_state *f, uint8_t st0, uint8_t st1)
{
	f->st0 |= st0;
	f->st1 |= st1;
	finish(f);
}

fdc_drive *cur(fdc_state *f)
{
	if (f->selected < 0 || f->selected > 3)
		return nullptr;
	return &f->d[f->selected];
}

track *get_track(fdc_state *f, int *key)
{
	fdc_drive *d = cur(f);
	if (!d || !d->img || !d->enabled)
		return nullptr;
	int k = d->cyl * 2 + d->side;
	if (key)
		*key = k;
	auto it = d->img->tracks.find(k);
	if (it == d->img->tracks.end())
		return nullptr;
	return &it->second;
}

void mark_dirty(fdc_state *f, int key)
{
	if (f->selected >= 0) {
		f->dirty[f->selected] = true;
		f->dirtykey[f->selected] = key;
	}
}

void write_bit(track &t, int &p, int bit)
{
	if (!t.bitlen)
		return;
	uint8_t &c = t.cells[p];
	c = bit ? 1 : 0;
	if (++p >= t.bitlen)
		p = 0;
}

void write_byte(track &t, int &p, int &ctx, uint8_t v, bool feed, uint16_t &crc)
{
	for (int i = 7; i >= 0; i--) {
		int b = (v >> i) & 1;
		write_bit(t, p, (ctx || b) ? 0 : 1);
		write_bit(t, p, b);
		ctx = b;
	}
	if (feed)
		crc = crc_ccitt_update(crc, v);
}

void write_mark(track &t, int &p, uint16_t mark)
{
	for (int i = 15; i >= 0; i--)
		write_bit(t, p, (mark >> i) & 1);
}

void prepare_read_sector(fdc_state *f)
{
	fdc_drive *d = cur(f);
	int key;
	track *t = get_track(f, &key);
	if (!d || !t) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	decoded dec;
	decode_track(*t, dec);
	size_t am, df;
	if (!find_id(dec, f->trk, f->sec, 0, &am, &df)) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	size_t di;
	uint8_t dam;
	if (!find_data_am(dec, df, &di, &dam)) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	uint8_t len = dec.e[am + 4].val;
	int n = 128 << (len & 7);
	if (n > 32768)
		n = 32768;
	f->buf.clear();
	f->buf.reserve((size_t)n + 2);
	uint16_t crc = 0xffff;
	for (int i = 0; i < 3; i++)
		crc = crc_ccitt_update(crc, 0xa1);
	crc = crc_ccitt_update(crc, dam);
	for (int i = 0; i < n; i++) {
		if (di + 1 + (size_t)i >= dec.e.size())
			break;
		uint8_t v = dec.e[di + 1 + i].val;
		f->buf.push_back(v);
		crc = crc_ccitt_update(crc, v);
	}
	uint16_t expect = (uint16_t)((dec.e.size() > di + 1 + (size_t)n + 1 ?
		(dec.e[di + 1 + n].val << 8) : 0) |
		(dec.e.size() > di + 2 + (size_t)n ? dec.e[di + 2 + n].val : 0));
	if (crc != expect)
		f->st1 |= ST1_CRC;
	if (dam == 0xf8 || dam == 0xf9)
		f->st1 |= ST1_SU;
	f->idx = 0;
	f->st = S_READ;
}

void prepare_write_sector(fdc_state *f)
{
	fdc_drive *d = cur(f);
	int key;
	track *t = get_track(f, &key);
	if (!d || !t) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	decoded dec;
	decode_track(*t, dec);
	size_t am, df, di;
	uint8_t dam;
	if (!find_id(dec, f->trk, f->sec, 0, &am, &df)) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	if (!find_data_am(dec, df, &di, &dam)) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	uint8_t len = dec.e[am + 4].val;
	f->wr.clear();
	f->buf.clear();
	f->buf.reserve((size_t)(128 << (len & 7)));
	f->idx = 0;
	f->st = S_WRITE;
	f->st1 &= ~ST1_SU;
	track &tr = *t;
	int p = dec.e[di].pos - 256;
	while (p < 0)
		p += tr.bitlen;
	int ctx = cell(tr, p ? p - 1 : tr.bitlen - 1);
	uint16_t crc = 0xffff;
	for (int i = 0; i < 12; i++)
		write_byte(tr, p, ctx, 0, false, crc);
	for (int i = 0; i < 3; i++) {
		write_mark(tr, p, 0x4489);
		crc = crc_ccitt_update(crc, 0xa1);
	}
	write_byte(tr, p, ctx, dam, true, crc);
	f->wr.push_back((uint8_t)key);
	f->wr.push_back((uint8_t)((128 << (len & 7)) & 0xff));
	f->wr.push_back((uint8_t)(((128 << (len & 7)) >> 8) & 0xff));
	f->wr.push_back((uint8_t)(p & 0xff));
	f->wr.push_back((uint8_t)((p >> 8) & 0xff));
	f->wr.push_back((uint8_t)((p >> 16) & 0xff));
	f->wr.push_back((uint8_t)((p >> 24) & 0xff));
	f->wr.push_back((uint8_t)ctx);
	f->wr.push_back((uint8_t)(crc >> 8));
	f->wr.push_back((uint8_t)(crc & 0xff));
	f->wr.push_back(dam);
	mark_dirty(f, key);
	set_drq(f, 1);
}

void prepare_read_address(fdc_state *f)
{
	int key;
	track *t = get_track(f, &key);
	if (!t) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	decoded dec;
	decode_track(*t, dec);
	size_t am, dummy;
	if (!find_id(dec, -1, -1, 0, &am, &dummy)) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	f->buf.clear();
	for (size_t i = 1; i <= 6; i++)
		f->buf.push_back(dec.e[am + i].val);
	if (dec.e[am + 1].val == 0xf8 || dec.e[am + 1].val == 0xf9)
		f->st1 |= ST1_SU;
	f->idx = 0;
	f->st = S_RDADDR;
}

void prepare_read_track(fdc_state *f)
{
	int key;
	track *t = get_track(f, &key);
	if (!t) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	decoded dec;
	decode_track(*t, dec);
	f->buf.clear();
	for (auto &e : dec.e)
		if (!e.sync)
			f->buf.push_back(e.val);
	f->idx = 0;
	f->st = S_RDTRK;
}

void prepare_write_track(fdc_state *f)
{
	int key;
	track *t = get_track(f, &key);
	if (!t) {
		fail(f, ST0_RNF, ST1_RNF);
		return;
	}
	f->wr.clear();
	f->wr.push_back((uint8_t)key);
	f->idx = 0;
	f->wr_crc = 0xffff;
	f->wr_ctx = 1;
	f->wr_started = false;
	f->st = S_WRTRK;
	mark_dirty(f, key);
	set_drq(f, 1);
}

void prepare(fdc_state *f)
{
	fdc_drive *d = cur(f);
	if (!d || !d->img) {
		fail(f, ST0_NR, 0);
		return;
	}
	if ((f->st0 & ST0_WP)) {
		fail(f, ST0_WP, ST1_WP);
		return;
	}
	switch (f->cmd & 0xf0) {
	case 0x80: prepare_read_sector(f); break;
	case 0xa0: prepare_write_sector(f); break;
	case 0xc0: prepare_read_address(f); break;
	case 0xe0: prepare_read_track(f); break;
	case 0xf0: prepare_write_track(f); break;
	default: finish(f); break;
	}
}

void step_read(fdc_state *f)
{
	if (!f->drq)
		return;
	if (f->idx < f->buf.size()) {
		f->dat = f->buf[f->idx++];
		set_drq(f, 1);
		if (f->idx == f->buf.size()) {
			/* last byte; finish on next step */
			f->st1 &= ~ST1_DRQ;
		}
	}
	if (f->idx >= f->buf.size()) {
		if (f->st == S_RDADDR && f->buf.size()) {
			/* nothing */
		}
		finish(f);
		f->st1 &= ~ST1_DRQ;
	}
}

void step_write(fdc_state *f)
{
	if (f->drq)
		return; /* waiting for host */
	if (!f->wr.empty() && f->wr[0] == 0xff && f->st == S_WRITE) {
		/* handled below */
	}
}

fdc_state *as_state(void *p)
{
	return (fdc_state *)p;
}

fdc_state *fdc_create(void)
{
	fdc_state *f = new fdc_state;
	f->st0 = 0;
	return f;
}

void fdc_free(fdc_state *f)
{
	delete f;
}

void fdc_set_ops(fdc_state *f, const fdc_ops *ops)
{
	if (ops)
		f->ops = *ops;
}

void fdc_set_media(fdc_state *f, int drive, image *img)
{
	if (drive < 0 || drive > 3)
		return;
	f->d[drive].img = img;
}

void fdc_select(fdc_state *f, int drive, int side)
{
	f->selected = drive;
	if (drive >= 0 && drive < 4)
		f->d[drive].side = side & 1;
}

void fdc_reset(fdc_state *f, int cold)
{
	for (int i = 0; i < 4; i++) {
		f->d[i].cyl = 0;
		f->d[i].side = 0;
		f->dirty[i] = false;
		f->dirtykey[i] = -1;
	}
	f->st0 = (f->st0 & ST0_WP);
	f->st1 = 0;
	f->busy = false;
	f->st = S_IDLE;
	set_drq(f, 0);
	(void)cold;
}

void fdc_set_drive_enabled(fdc_state *f, int drive, int on)
{
	if (drive >= 0 && drive < 4)
		f->d[drive].enabled = on != 0;
}

void fdc_set_double_sided(fdc_state *f, int drive, int on)
{
	if (drive >= 0 && drive < 4)
		f->d[drive].double_sided = on != 0;
}

void fdc_write(fdc_state *f, int reg, uint8_t v)
{
	switch (reg) {
	case 0: {
		f->cmd = v;
		uint8_t type = v & 0xf0;
		if (type == 0xd0) {
			finish(f);
			return;
		}
		f->st0 = (f->st0 & ST0_WP) | ST0_BUSY;
		f->st1 = 0;
		if (type == 0x00) {
			if (cur(f))
				cur(f)->cyl = 0;
			f->st0 |= ST0_TR0;
			finish(f);
			return;
		}
		if (type == 0x10) {
			if (cur(f))
				cur(f)->cyl = f->trk;
			finish(f);
			return;
		}
		if (type == 0x20 || type == 0x30) {
			if (cur(f)) {
				if (v & 0x40) cur(f)->cyl++;
				else if (v & 0x20) cur(f)->cyl--;
				if (cur(f)->cyl < 0) cur(f)->cyl = 0;
			}
			finish(f);
			return;
		}
		if (type == 0x40 || type == 0x50 || type == 0x60 || type == 0x70) {
			if (cur(f)) {
				if (type == 0x40 || type == 0x50) cur(f)->cyl++;
				else if (cur(f)->cyl > 0) cur(f)->cyl--;
			}
			finish(f);
			return;
		}
		f->busy = true;
		f->delay = true;
		f->due = f->time + 20000;
		break;
	}
	case 1: f->trk = v; break;
	case 2: f->sec = v; break;
	case 3:
		f->dat = v;
		set_drq(f, 0);
		break;
	}
}

uint8_t fdc_read(fdc_state *f, int reg)
{
	if (reg == 0) {
		uint8_t st = f->st0;
		if ((f->cmd & 0xf0) == 0x80 || (f->cmd & 0xf0) == 0xa0)
			st = (uint8_t)((st & 0x0d) | (f->st1 & 0x7f));
		else
			st = (uint8_t)((st & 0x0d) | (f->st1 & 0x3f));
		f->st0 &= ~ST0_INDEX;
		if (!(f->st0 & ST0_BUSY) && f->st == S_IDLE) {
			/* status read acknowledges the interrupt */
		}
		return st;
	}
	if (reg == 3) {
		uint8_t v = f->dat;
		set_drq(f, 0);
		return v;
	}
	if (reg == 1)
		return f->trk;
	return f->sec;
}

void fdc_emulate(fdc_state *f, uint64_t cycles)
{
	f->time += cycles;
	if (!f->busy)
		return;
	if (f->delay) {
		if (f->time < f->due)
			return;
		f->delay = false;
		prepare(f);
		if (!f->busy)
			return;
	}
	while (f->time >= f->due && f->busy) {
		if (f->st == S_READ || f->st == S_RDADDR || f->st == S_RDTRK) {
			if (!f->drq) {
				if (f->idx >= f->buf.size()) {
					finish(f);
					break;
				}
				f->dat = f->buf[f->idx++];
				set_drq(f, 1);
			} else {
				/* host has not consumed the byte yet */
				break;
			}
		} else if (f->st == S_WRITE) {
			if (f->drq) {
				/* waiting for the host */
				break;
			}
			uint8_t key = f->wr[0];
			mark_dirty(f, key);
			int len = f->wr[1] | (f->wr[2] << 8);
			int p = f->wr[3] | (f->wr[4] << 8) | (f->wr[5] << 16) | (f->wr[6] << 24);
			int ctx = f->wr[7];
			uint16_t crc = (uint16_t)((f->wr[8] << 8) | f->wr[9]);
			uint8_t dam = f->wr[10];
			(void)key; (void)dam;
			track *t = get_track(f, nullptr);
			if (!t) {
				fail(f, ST0_RNF, ST1_RNF);
				break;
			}
			if (f->idx < (size_t)len) {
				write_byte(*t, p, ctx, f->dat, true, crc);
				f->idx++;
			} else if (f->idx == (size_t)len) {
				uint16_t c = crc;
				for (int i = 0; i < 2; i++) {
					uint8_t b = i ? (c & 0xff) : (c >> 8);
					write_byte(*t, p, ctx, b, i == 0, crc);
				}
				f->idx++;
			} else {
				write_byte(*t, p, ctx, 0xff, false, crc);
				finish(f);
				break;
			}
			f->wr[3] = (uint8_t)(p & 0xff);
			f->wr[4] = (uint8_t)((p >> 8) & 0xff);
			f->wr[5] = (uint8_t)((p >> 16) & 0xff);
			f->wr[6] = (uint8_t)((p >> 24) & 0xff);
			f->wr[7] = (uint8_t)ctx;
			f->wr[8] = (uint8_t)(crc >> 8);
			f->wr[9] = (uint8_t)(crc & 0xff);
			set_drq(f, 1);
			f->due += 64;
		} else if (f->st == S_WRTRK) {
			if (f->drq)
				break;
			uint8_t v = f->dat;
			int key = f->wr[0];
			mark_dirty(f, key);
			track *t = get_track(f, nullptr);
			if (!t) {
				fail(f, ST0_RNF, ST1_RNF);
				break;
			}
			int p = f->idx % (t->bitlen ? t->bitlen : 1);
			if (v == 0xf5) {
				if (!f->wr_started) { f->wr_crc = 0xffff; f->wr_started = true; }
				write_mark(*t, p, 0x4489);
				f->wr_crc = crc_ccitt_update(f->wr_crc, 0xa1);
				f->wr_ctx = 1;
			} else if (v == 0xf6) {
				if (!f->wr_started) { f->wr_crc = 0xffff; f->wr_started = true; }
				write_mark(*t, p, 0x5224);
				f->wr_ctx = 1;
			} else if (v == 0xf7) {
				uint16_t c = f->wr_crc;
				write_byte(*t, p, f->wr_ctx, c >> 8, false, f->wr_crc);
				write_byte(*t, p, f->wr_ctx, c & 0xff, false, f->wr_crc);
				f->wr_crc = 0xffff;
				f->wr_started = false;
			} else {
				write_byte(*t, p, f->wr_ctx, v, true, f->wr_crc);
			}
			f->idx = (size_t)p;
			set_drq(f, 1);
			f->due += 64;
		} else {
			break;
		}
	}
}

void fdc_status(fdc_state *f, uint8_t *cmd, uint8_t *head, uint8_t *track,
	uint8_t *sector, uint8_t *side)
{
	if (cmd) *cmd = f->cmd;
	if (head && f->selected >= 0) *head = (uint8_t)f->d[f->selected].cyl;
	if (track) *track = f->trk;
	if (sector) *sector = f->sec;
	if (side && f->selected >= 0) *side = (uint8_t)f->d[f->selected].side;
}

bool fdc_take_dirty(fdc_state *f, int &drive, int &track)
{
	for (int i = 0; i < 4; i++) {
		if (f->dirty[i] && f->dirtykey[i] >= 0) {
			drive = i;
			track = f->dirtykey[i];
			f->dirty[i] = false;
			f->dirtykey[i] = -1;
			return true;
		}
	}
	return false;
}

} // namespace ipf_own
