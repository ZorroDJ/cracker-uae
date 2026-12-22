/*
 * Native IPF decoder for libipf.
 *
 * Faithful implementation of the SPS encoder model: ring-buffer track image
 * written from the image startbit, stream reader with explicit sample sizes,
 * forward/backward gap streams, MFM fixup and overlap flip.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "ipf_own.h"

#include <cstring>

namespace ipf_own {
namespace {

constexpr uint8_t C0 = 0;
constexpr uint8_t C1 = 1;
constexpr uint8_t CW = 2;

constexpr uint32_t MFMREADLEN = 16;
constexpr uint32_t RAWREADLEN = 32;
constexpr uint32_t MFMINDEXMASK = 0xffff;

uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
		((uint32_t)p[2] << 8) | p[3];
}

uint32_t crc32r(const uint8_t *data, uint32_t size)
{
	uint32_t crc = 0xffffffff;
	for (uint32_t i = 0; i < size; i++) {
		crc ^= data[i];
		for (int j = 0; j < 8; j++)
			crc = (crc & 1) ? (crc >> 1) ^ 0xedb88320 : crc >> 1;
	}
	return ~crc;
}

uint32_t rdvalue(const uint8_t *p, int vc)
{
	uint32_t v = 0;
	for (int i = 0; i < vc; i++)
		v = (v << 8) | p[i];
	return v;
}

struct track_info {
	int key = -1;
	uint32_t cylinder = 0, head = 0, type = 0;
	uint32_t sigtype = 0, process = 0;
	uint32_t startbit = 0;
	uint32_t trackbits_v = 0;
	uint32_t block_count = 0, track_flags = 0;
	bool trackbits_flag = false;
	bool info_set = false;
	const uint8_t *payload = nullptr;
	uint32_t payload_size = 0;
};

struct block_desc {
	uint32_t data = 0;
	uint32_t gap = 0;
	uint32_t gapofs = 0;
	uint32_t dataofs = 0;
	uint32_t enc = 0;
	uint32_t flags = 0;
	uint32_t gapval = 0;
};

struct sample {
	int kind = 0;         /* 0 mfm, 1 raw mark, 2 weak */
	uint32_t bits = 0;    /* natural size in bits */
	const uint8_t *data = nullptr;
	uint32_t count = 0;   /* explicit total size in bits, 0 = none */
	bool mark = false;
};

struct stream {
	bool isgap = false;
	bool dmb = false;
	bool allowloop = false;

	std::vector<sample> sm;
	int cur = -1;
	uint32_t sampleofs = 0;
	uint32_t bmask = 0x80;
	uint32_t streambc = 0;
	uint32_t remstreambc = 0;
	uint32_t remsamplebc = 0;
	uint32_t samplebc = 0;
	bool readend = false;
	bool rawmode = false;

	int loopofs = -1;
	int looptype = 0;     /* 0 none, 1 auto, 2 stream */
	bool backward = false; /* isitGap1: fills in reverse */
	uint32_t esfixbc = 0, esloopbc = 0;
	bool scenable = false;
	int scofs = -1;
	uint32_t scmul = 0;
	bool weakhit = false; /* a flakey field was written (CAPS fdpsize) */
	bool inited = false;
};

struct ring {
	std::vector<uint8_t> *c;
	uint32_t trackbc;
	std::vector<cell_range> *weak_ranges;

	int bit(uint32_t pos) const
	{
		/* Weak cells are placeholders for zero-filled decoder data. */
		return (*c)[pos % trackbc] == C1;
	}
	void write_field(uint32_t &pos, uint32_t value, uint32_t bc)
	{
		bool wrappos = pos + bc > trackbc;
		(void)wrappos;
		for (uint32_t i = 0; i < bc; i++) {
			(*c)[pos % trackbc] = (value >> (bc - 1 - i)) & 1 ? C1 : C0;
			if (++pos >= trackbc)
				pos -= trackbc;
		}
	}
	void mark_weak(uint32_t pos, uint32_t bc)
	{
		cell_range range;
		range.start = pos % trackbc;
		range.size = bc;
		weak_ranges->push_back(range);
		for (uint32_t i = 0; i < bc; i++) {
			(*c)[pos % trackbc] = CW;
			if (++pos >= trackbc)
				pos -= trackbc;
		}
	}
};

/* Parse a gap or data stream description; consumed receives bytes used. */
bool parse_stream(stream &st, const uint8_t *p, uint32_t size, uint32_t *consumed)
{
	uint32_t ofs = 0;
	uint32_t pending = 0;
	st.sm.clear();
	while (ofs < size) {
		uint8_t code = p[ofs++];
		int vc = code >> 5;
		int type = code & 0x1f;
		uint32_t count = 0;
		if (vc) {
			if (ofs + (uint32_t)vc > size)
				return false;
			count = rdvalue(p + ofs, (int)vc);
			ofs += vc;
		}
		if (st.isgap) {
			switch (type) {
			case 0:
				if (count)
					return false;
				if (consumed)
					*consumed = ofs;
				return true;
			case 1:
				pending = count;
				continue;
			case 2: {
				if (!count)
					return false;
				uint32_t bytes = (count + 7) / 8;
				if (ofs + bytes > size)
					return false;
				sample s;
				s.kind = 0;
				s.bits = count;
				s.count = pending;
				s.data = p + ofs;
				st.sm.push_back(s);
				pending = 0;
				ofs += bytes;
				continue;
			}
			default:
				return false;
			}
		}
		/* backward gap streams may end at the region without an END marker */
		if (st.isgap && ofs >= size && st.sm.size())
			return true;
		/* data stream */
		uint32_t bits = st.dmb ? count : count * 8;
		switch (type) {
		case 0:
			if (count)
				return false;
			if (consumed)
				*consumed = ofs;
			return true;
		case 1:
		case 2:
		case 3: {
			if (!count)
				return false;
			uint32_t bytes = (bits + 7) / 8;
			if (ofs + bytes > size)
				return false;
			sample s;
			s.kind = (type == 1) ? 1 : 0;
			s.bits = bits;
			s.data = p + ofs;
			s.mark = (type == 1);
			st.sm.push_back(s);
			ofs += bytes;
			break;
		}
		case 5: {
			if (!count)
				return false;
			sample s;
			s.kind = 2;
			s.bits = bits;
			st.sm.push_back(s);
			break;
		}
		default:
			return false;
		}
	}
	return false;
}

/* GetSample: advance to the next sample. */
bool get_sample(stream &st)
{
	st.streambc = 0;
	st.remstreambc = 0;
	st.sampleofs = 0;
	st.bmask = 0x80;

	for (;;) {
		if (st.cur + 1 >= (int)st.sm.size()) {
			st.readend = true;
			return false;
		}
		st.cur++;
		const sample &s = st.sm[st.cur];
		/* A weak sample must not inherit raw mode from the previous mark. */
		st.rawmode = s.mark;
		if (s.kind == 2) {
			st.samplebc = 8;
			st.remsamplebc = 8;
			st.remstreambc = s.bits ? s.bits : 8;
			break;
		}
		/* CAPS GetSample resets isiemType for every sample; only the mark
		 * chunk overrides it (raw) */
		if (!s.bits) {
			st.readend = true;
			return false;
		}
		st.samplebc = s.bits;
		st.remsamplebc = s.bits;
		st.remstreambc = s.count ? s.count : s.bits;
		break;
	}

	if (st.scenable && st.cur == st.scofs) {
		st.remstreambc += st.scmul * st.samplebc;
		st.streambc = st.remstreambc;
	}
	return true;
}

/* ReadSampleInit: loop reset or advance. True = stop reading. */
bool init_next(stream &st)
{
	if (st.readend)
		return true;
	/* Repetitions are already represented by remstreambc and samplebc.
	 * Repeating an exhausted fixed sample here hides later gap samples. */
	bool wasraw = st.rawmode;
	if (!get_sample(st))
		return true;
	if (st.readend)
		return true;
	if (st.rawmode != wasraw || st.sm[st.cur].kind == 2)
		return true;
	return false;
}

/* ReadSample: read up to maxbc bits from the current sample stream. */
uint32_t read_bits(stream &st, uint32_t maxbc, uint32_t &val)
{
	uint32_t act = 0;
	val = 0;
	while (maxbc > 0) {
		if (!st.remstreambc) {
			if (init_next(st))
				break;
			if (!st.remstreambc)
				continue;
		}
		if (!st.remsamplebc)
			break;
		const uint8_t *sd = st.sm[st.cur].data;
		while (maxbc > 0) {
			uint8_t byte = sd ? sd[st.sampleofs] : 0;
			val = (val << 1) | ((byte & st.bmask) ? 1 : 0);
			act++;
			maxbc--;
			if (!--st.remsamplebc) {
				st.remsamplebc = st.samplebc;
				st.sampleofs = 0;
				st.bmask = 0x80;
			} else if (!(st.bmask >>= 1)) {
				st.sampleofs++;
				st.bmask = 0x80;
			}
			if (!--st.remstreambc)
				break;
		}
	}
	return act;
}

/* One MFM code word: 16 data bits -> 32 cells, previous data bit lv. */
uint32_t mfm_word(uint32_t v, int lv)
{
	uint32_t code = 0;
	for (int i = 15; i >= 0; i--) {
		int b = (v >> i) & 1;
		code <<= 2;
		if (b)
			code |= 1;
		else if (!lv)
			code |= 2;
		lv = b;
	}
	return code;
}

/* ProcessStream equivalent. */
void emit_stream(ring &r, stream &st, uint32_t &pos, uint32_t maxbc,
	uint32_t skipbc, bool encnew)
{
	if (!maxbc)
		return;
	int lv = encnew ? 0 : r.bit(pos ? pos - 1 : r.trackbc - 1);

	/* ResetStream equivalent: the first sample is loaded before SetLoop,
	 * so the loop sizing does not apply to it */
	if (st.cur < 0 && !st.sm.empty())
		get_sample(st);

	while (maxbc > 0 && !st.readend) {
		if (!st.remstreambc) {
			if (init_next(st)) {
				if (st.readend)
					break;
				continue;
			}
			if (!st.remstreambc)
				continue;
		}

		if (st.rawmode) {
			uint32_t val = 0;
			uint32_t rb = read_bits(st, RAWREADLEN, val);
			if (!rb) {
				if (st.readend)
					break;
				continue;
			}			uint32_t wb = rb;			if (wb > skipbc) {
				wb -= skipbc;
				skipbc = 0;
				if (wb > maxbc) {
					val >>= (wb - maxbc);
					wb = maxbc;
				}
				r.write_field(pos, val, wb);
				maxbc -= wb;
			} else {
				skipbc -= wb;
			}
			/* CAPS: re-entering the MFM handler re-reads the previous
			 * cell from the track buffer */
			if (maxbc > 0 && !st.readend)
				lv = r.bit(pos ? pos - 1 : r.trackbc - 1);
			continue;
		}

		if (st.sm[st.cur].kind == 2) {
			uint32_t wb = st.remstreambc * 2;
			st.weakhit = true;
			if (wb > skipbc) {
				wb -= skipbc;
				skipbc = 0;
				if (wb > maxbc)
					wb = maxbc;
				r.mark_weak(pos, wb);
				pos = (pos + wb) % r.trackbc;
				maxbc -= wb;
			} else {
				skipbc -= wb;
			}
			/* CAPS: the weak sample is fully consumed by the emit */
			st.remstreambc = 0;
			st.remsamplebc = 0;
			lv = r.bit(pos ? pos - 1 : r.trackbc - 1);
			continue;
		}

		uint32_t val = 0;
		uint32_t rb = read_bits(st, MFMREADLEN, val);
		if (!rb) {
			if (st.readend)
				break;
			continue;
		}
		uint32_t wb = rb * 2;
		if (wb > skipbc) {
			wb -= skipbc;
			skipbc = 0;
			uint32_t encodebc = MFMREADLEN - ((wb + 1) >> 1);
			uint32_t mv = val << encodebc;
			uint32_t code = mfm_word(mv & MFMINDEXMASK, lv);
			if (lv & 1)
				code &= (1u << 31) - 1;
			code >>= encodebc * 2;
			if (wb > maxbc) {
				code >>= (wb - maxbc);
				wb = maxbc;
			}
			lv = (int)(code & 1);
			r.write_field(pos, code, wb);
			maxbc -= wb;
		} else {
			skipbc -= wb;
		}
	}
}

/* CalculateStreamSize + FindLoopPoint. */
bool calc_stream(stream &st)
{
	st.loopofs = -1;
	st.looptype = 0;
	st.esfixbc = 0;
	st.esloopbc = 0;
	if (!st.allowloop)
		return true;

	int loopfound = 0;
	uint32_t loopsize = 0;
	bool rawmode = false;

	for (size_t i = 0; i < st.sm.size(); i++) {
		const sample &s = st.sm[i];
		if (s.mark)
			rawmode = true;
		if (st.isgap) {
			if (i == 0) {
				st.loopofs = (int)i;
				loopsize = s.count ? s.count : s.bits;
			} else if (!s.count && loopfound) {
				return false;
			}
			if (!s.count) {
				loopfound = 1;
				st.loopofs = (int)i;
				loopsize = s.bits;
				st.esloopbc = 0;
			}
		}
		uint32_t rem = s.count ? s.count : s.bits;
		uint32_t enc = (rawmode || s.kind == 1) ? rem : rem * 2;
		st.esfixbc += enc;
		if ((int)i == st.loopofs)
			st.esloopbc += (rawmode || s.kind == 1) ? s.bits : s.bits * 2;
	}
	st.looptype = loopsize ? (loopfound ? 2 : 1) : 0;
	if (!loopsize)
		st.loopofs = -1;
	return true;
}

/*
 * ProcessBlockGap for a single enabled stream: applies the loop scaling and
 * the backward skip, then writes size cells.
 */
void emit_gap_stream(ring &r, stream &st, uint32_t &pos, uint32_t size, bool encnew)
{
	st.weakhit = false;
	uint32_t skipbc = 0;
	if (st.esfixbc >= size) {
		st.scenable = false;
		if (st.backward)
			skipbc = st.esfixbc - size;
	} else {
		uint32_t miss = size - st.esfixbc;
		uint32_t scnt = miss / st.esloopbc;
		uint32_t smod = miss % st.esloopbc;
		if (smod) {
			scnt++;
			if (st.backward)
				skipbc = st.esloopbc - smod;
		}
		st.scenable = true;
		st.scofs = st.loopofs;
		st.scmul = scnt;
	}
	emit_stream(r, st, pos, size, skipbc, encnew);
}

void gen_timings(const track_info &t, std::vector<uint32_t> &track,
	uint32_t trackbc, uint32_t startbit, const std::vector<block_desc> &bd,
	std::vector<uint32_t> &byte_timing)
{
	int tb = (int)((trackbc + 7) / 8);
	if (tb <= 0)
		return;
	std::vector<int> bt((size_t)tb, 1000);
	int sd = (int)((startbit % trackbc) >> 3);
	int pos = sd;

	auto adjust = [&](int p, int bs, int delta) {
		for (int cp = 0; cp < bs; cp++) {
			int q = p + cp;
			while (q >= tb)
				q -= tb;
			while (q < 0)
				q += tb;
			bt[(size_t)q] += delta;
		}
	};
	auto advance = [&](int bs, int gs) {
		pos += bs + gs;
		while (pos >= tb)
			pos -= tb;
	};
	int lg = 0;
	if (!bd.empty()) {
		uint32_t lastgap = bd.back().gap;
		lg = (int)((lastgap + 7) / 8);
	}

	uint32_t maskkey = bd.empty() ? 0 : be32(t.payload + 24);
	uint32_t keymask = 1;

	for (size_t blk = 0; blk < bd.size(); blk++) {
		int bs = (int)((bd[blk].data + 7) / 8);
		int gs = (int)((bd[blk].gap + 7) / 8);
		switch (t.type) {
		case 2:
			break;
		case 3:
			if (blk == 4) adjust(pos - lg, bs + lg, -55);
			else if (blk == 5) adjust(pos - lg, bs + lg, -5);
			else if (blk == 6) adjust(pos - lg, bs + lg, 45);
			break;
		case 4:
			if (blk == 0) adjust(pos - lg, bs + lg, -55);
			else if (blk == 1) adjust(pos - lg, bs + lg, -5);
			else if (blk == 2) adjust(pos - lg, bs + lg, 45);
			break;
		case 5:
			if (blk == 5) adjust(pos, bs, 50);
			break;
		case 6:
			if (blk == 1) adjust(pos, bs, 100);
			else if (blk == 2) adjust(pos, bs, -100);
			break;
		case 7:
			if (blk == 1) adjust(pos, bs, 50);
			break;
		case 8:
			if (blk == 1) adjust(pos, bs, 100);
			else if (blk == 2) adjust(pos, bs, 50);
			else if (blk == 4) adjust(pos, bs, -50);
			else if (blk == 5) adjust(pos, bs, -100);
			else if (blk == 6) adjust(pos, bs, -150);
			break;
		case 9:
			if (blk) {
				adjust(pos, bs, (maskkey & keymask) ? -50 : 50);
				keymask <<= 1;
			}
			break;
		default:
			return;
		}
		advance(bs, gs);
		lg = gs;
	}

	uint32_t cum = 0;
	byte_timing.resize((size_t)tb);
	for (int b = 0; b < tb; b++) {
		int v = bt[(size_t)b];
		if (v < 100)
			v = 100;
		byte_timing[(size_t)b] = (uint32_t)v;
		cum += (uint32_t)v;
		v = (int)cum;
		for (int k = 0; k < 8; k++) {
			int idx = b * 8 + k;
			if (idx < (int)trackbc)
				track[(size_t)idx] = (uint32_t)(v / 8 + (k < v % 8 ? 1 : 0));
		}
	}
}


bool gen_track_impl(track_info &t, track &out, const parse_options &options)
{
	out.density_type = t.type;
	if (t.type == 1) {
		/* CAPS GenerateNoiseTrack: gaps of 9 zeros MFM-rotated */
		uint32_t sz = t.trackbits_flag ? t.trackbits_v : 100000;
		static const uint8_t NSEQ[] = { 0,0,0,0,0,0,0,1,0,0,0,1,0,0,0,0,0,0,0,0,0,0,1,1,0,0,0,0,1,1,1,1 };
		out.cells.resize(sz);
		out.timing.assign(sz, 2000);
		for (uint32_t i = 0; i < sz; i++)
			out.cells[i] = NSEQ[i & 31];
		int bytes = (int)((sz + 7) / 8);
		for (int p = 0; p < bytes; p++) {
			uint32_t v = 1000;
			if (p & 512)
				v += (uint32_t)((p % 99) + (p & 31));
			else
				v -= (uint32_t)((p % 121) - (p & 31));
			for (int k = 0; k < 8; k++) {
				int idx = p * 8 + k;
				if (idx < (int)sz)
					out.timing[(size_t)idx] = v / 8 + (k < (int)(v % 8) ? 1 : 0);
			}
		}
		out.bitlen = (int)sz;
		out.overlap = -1;
		/* CAPS signals FLAKEY only when weak chunks were recorded; a pure
		 * noise track is a strong uniform track with noise density */
		out.weak = false;
		out.variant = true;
		return true;
	}

	if (!t.payload || t.payload_size < 32 * t.block_count || !t.block_count) {		return false;
	}

	/* block descriptors and track geometry */
	std::vector<block_desc> bd(t.block_count);
	uint32_t databc = 0, gapbc = 0;
	for (uint32_t i = 0; i < t.block_count; i++) {
		const uint8_t *h = t.payload + 32 * i;
		bd[i].data = be32(h);
		bd[i].gap = be32(h + 4);
		if (bd[i].gap < 8)
			bd[i].gap = 0;
		bd[i].gapofs = be32(h + 8);
		bd[i].dataofs = be32(h + 28);
		bd[i].enc = be32(h + 16);
		bd[i].flags = be32(h + 20);
		bd[i].gapval = be32(h + 24);
		if (bd[i].enc != 1 && bd[i].enc != 2) {
			return false;
		}
		databc += bd[i].data;
		gapbc += bd[i].gap;
	}
	uint32_t dsctrackbc = databc + gapbc;
	uint32_t trackbits = options.preserve_bit_length ? dsctrackbc : (dsctrackbc + 7) & ~7u;
	if (!trackbits)
		return false;
	uint32_t trackdiff = trackbits - dsctrackbc;
	uint32_t startbit = t.startbit % trackbits;

	ring r;
	r.c = &out.cells;
	r.trackbc = trackbits;
	r.weak_ranges = &out.weak_ranges;
	out.cells.assign(trackbits, C0);
	out.start_bit = startbit;
	out.blocks.resize(t.block_count);

	uint32_t pos = startbit;
	uint32_t encwrite = 0;
	bool weak_emitted = false;
	bool gsvalid = false;
	uint32_t gspos = 0;
	std::vector<uint32_t> fdbit(t.block_count);

	for (uint32_t blk = 0; blk < t.block_count; blk++) {
		uint8_t synval[2];
		uint32_t datasize = bd[blk].data;
		uint32_t gapsize = bd[blk].gap;
		if (blk == t.block_count - 1) {
			if (!gapsize && trackdiff) {
			return false;
			}
			gapsize += trackdiff;
		}

		fdbit[blk] = pos;
		block_info &bi = out.blocks[blk];
		bi.descriptor_data = be32(t.payload + 32 * blk);
		bi.descriptor_gap = be32(t.payload + 32 * blk + 4);
		bi.data_size = datasize;
		bi.gap_size = gapsize;
		bi.data_start = pos;
		bi.cell_type = t.sigtype;
		bi.encoding = bd[blk].enc;

		/* block data stream */
		stream dsi;
		dsi.isgap = false;
		dsi.dmb = (bd[blk].flags & 4) != 0;
		dsi.allowloop = false;
		{
			uint32_t start = bd[blk].dataofs;
			uint32_t end = (blk + 1 < t.block_count) ?
				bd[blk + 1].dataofs : t.payload_size;
			if (start >= end || end > t.payload_size)
				return false;
			if (!parse_stream(dsi, t.payload + start, end - start, nullptr))
				return false;
			}
		uint32_t before = pos;
		if (dsi.sm.empty() || dsi.sm.front().kind != 0)
			fdbit[blk] = trackbits; // raw marks/weak data have no first MFM clock
		dsi.weakhit = false;
		emit_stream(r, dsi, pos, datasize, 0, encwrite == 0);
		if (dsi.weakhit)
			weak_emitted = true;
		encwrite += datasize;
		uint32_t wrote = (pos - before + trackbits) % trackbits;
		if (wrote != datasize % trackbits)
			return false;
		bi.gap_start = pos;

		/* block gap */
		if (!gapsize)
			continue;

		stream g[2];
		uint32_t consumed[2] = { 0, 0 };
		bool present[2] = { (bd[blk].flags & 1) != 0, (bd[blk].flags & 2) != 0 };
		uint32_t gaptype = bd[blk].flags & 3;

		for (int which = 0; which < 2; which++) {
			g[which] = stream();
			g[which].isgap = true;
			g[which].backward = which != 0;
			g[which].allowloop = true;
			if (!gaptype) {
				/* synthetic gap stream from the gap value */
				synval[which] = (uint8_t)bd[blk].gapval;
				sample s;
				s.kind = 0;
				s.bits = 8;
				s.count = 0;
				s.data = &synval[which];
				g[which].sm.push_back(s);
				consumed[which] = 1;
				continue;
			}
			if (!present[which])
				continue;
			uint32_t start, end;
			if (which == 0) {
				start = bd[blk].gapofs;
			} else {
				start = present[0] ?
					bd[blk].gapofs + consumed[0] : bd[blk].gapofs;
			}
			/* CAPS: a gap stream ends where the next stored gap stream
			 * begins; the last one ends where the data streams start */
			uint32_t nxt = t.block_count;
			for (uint32_t bls = blk + 1; bls < t.block_count; bls++) {
				if (bd[bls].flags & 3) {
					nxt = bls;
					break;
				}
			}
			end = (nxt < t.block_count) ? bd[nxt].gapofs :
				(t.block_count ? bd[0].dataofs : 0);
			if (end > t.payload_size)
				end = t.payload_size;
			if (start > end || start >= end)
				return false;
			if (!parse_stream(g[which], t.payload + start, end - start,
				&consumed[which]))
				return false;
		}
		/* leak of per-block synthetic buffers is bounded by block count */

		if (!calc_stream(g[0]) || !calc_stream(g[1])) {
			return false;
		}
		bool se0 = g[0].esfixbc || g[0].esloopbc;
		bool se1 = g[1].esfixbc || g[1].esloopbc;
		bool tl0 = se0 && g[0].looptype == 2;
		bool tl1 = se1 && g[1].looptype == 2;
		bi.before_mode = (uint32_t)g[0].looptype;
		bi.after_mode = (uint32_t)g[1].looptype;
		int secnt = (int)se0 + (int)se1;
		int tlcnt = (int)tl0 + (int)tl1;

		if (!secnt) {
			return false;
		}

		if (secnt == 1) {
			bi.gap_before = se0 ? gapsize : 0;
			bi.gap_after = se1 ? gapsize : 0;
			stream &st = se0 ? g[0] : g[1];
			emit_gap_stream(r, st, pos, gapsize, false);
			if (st.weakhit)
				weak_emitted = true;
		} else if (tlcnt == 1) {
			uint32_t fix0 = g[0].esfixbc, fix1 = g[1].esfixbc;
			uint32_t gs0, gs1;
			if (tl0) {
				gs1 = fix1 > gapsize ? gapsize : fix1;
				gs0 = gapsize - gs1;
			} else {
				gs0 = fix0 > gapsize ? gapsize : fix0;
				gs1 = gapsize - gs0;
			}
			bi.gap_before = gs0;
			bi.gap_after = gs1;
			if (se0) {				emit_gap_stream(r, g[0], pos, gs0, false);
				if (g[0].weakhit)
					weak_emitted = true;
			}
			gspos = pos;
			gsvalid = true;
			if (se1) {				emit_gap_stream(r, g[1], pos, gs1, false);
				if (g[1].weakhit)
					weak_emitted = true;
			}
		} else {
			uint32_t gs0 = g[0].esfixbc, gs1 = g[1].esfixbc;
			uint32_t fs = gs0 + gs1;			{
			static int once = 0;
			if (!once) { once = 1;
				if (tl0) { /* g0 split print */ }
			} }
			if (fs >= gapsize) {
				uint32_t rem = fs - gapsize;
				uint32_t r0 = rem >> 1, r1 = rem - r0;
				while (r0 || r1) {
					if (gs0 >= r0) { gs0 -= r0; r0 = 0; }
					else { r1 += r0 - gs0; r0 = 0; gs0 = 0; }
					if (gs1 >= r1) { gs1 -= r1; r1 = 0; }
					else { r0 += r1 - gs1; r1 = 0; gs1 = 0; }
				}
			} else {
				uint32_t miss = gapsize - fs;
				uint32_t m0 = miss >> 1;
				if (blk == t.block_count - 1) {
					uint32_t sbp = pos % trackbits;
					if (sbp + gs0 <= trackbits &&
						sbp + gs0 + miss >= trackbits)
						m0 = trackbits - (sbp + gs0);
				}
				uint32_t m1 = miss - m0;
				if (tl0) gs0 += m0; else m1 += m0;
				if (tl1) gs1 += m1; else gs0 += m1;
			}
			bi.gap_before = gs0;
			bi.gap_after = gs1;
			if (se0) {
				emit_gap_stream(r, g[0], pos, gs0, false);
				if (g[0].weakhit)
					weak_emitted = true;
			}
			gspos = pos;
			gsvalid = true;
			if (se1) {
				emit_gap_stream(r, g[1], pos, gs1, false);
				if (g[1].weakhit)
					weak_emitted = true;
			}
		}
	}

	if (pos != startbit) {
		return false;
	}

	/* MFMFixup: clear the first clock cell of each block when needed */
	for (uint32_t blk = 0; blk < t.block_count; blk++) {
		uint32_t fp = fdbit[blk];
		if (fp >= trackbits)
			continue;
		uint32_t lb = fp ? fp - 1 : trackbits - 1;
		if (r.bit(lb))
			out.cells[fp] = C0;
	}

	/* overlap */
	out.overlap = -1;
	if (gsvalid) {
		uint32_t ovl = gspos % trackbits;
		out.overlap = (int)(ovl >> 3);
		out.overlap_bit = (int)ovl;
		/* UpdateOverlap: flip 3 bits at the overlap position */
		if (options.update_overlap)
			for (int i = 0; i < 3; i++)
				out.cells[(ovl + i) % trackbits] ^= 1;
	}

	/* timing */
	out.timing.assign(trackbits, 2000);
	bool variant = false;
	if (t.type != 2) {
		gen_timings(t, out.timing, trackbits, startbit, bd, out.byte_timing);
		for (uint32_t v : out.timing)
			if (v != 2000) { variant = true; break; }
	}

		out.bitlen = (int)trackbits;
	out.weak = weak_emitted;
	/* density timing exists only where generated; the weak flag only
	 * drives the revolution count, like the reference loader */
	out.variant = variant;
	return true;
}

} /* anonymous namespace */

bool track_cells(const image &img, int track, std::vector<uint8_t> &cells,
	int &cylinders, int &heads, int &overlap)
{
	auto it = img.tracks.find(track);
	if (it == img.tracks.end())
		return false;
	cells = it->second.cells;
	cylinders = img.max_cyl - img.min_cyl + 1;
	heads = img.max_head - img.min_head + 1;
	overlap = it->second.overlap;
	return true;
}

bool parse_info_copy(const uint8_t *p, uint32_t &min_cyl, uint32_t &max_cyl,
	uint32_t &min_head, uint32_t &max_head)
{
	if (be32(p + 12) != 1)
		return false;
	uint32_t enc = be32(p + 16);
	if (enc != 1 && enc != 2)
		return false;
	if (be32(p + 20) != 1)
		return false;
	min_cyl = be32(p + 36);
	max_cyl = be32(p + 40);
	min_head = be32(p + 44);
	max_head = be32(p + 48);
	return min_cyl <= max_cyl && min_head <= max_head;
}

} /* namespace ipf_own */

/* Public entry points; the parser lives in this translation unit. */
#include <map>

namespace ipf_own {
namespace {

struct image_parse {
	std::map<int, track_info> tracks;
};

bool scan_all(const uint8_t *data, size_t size, uint32_t min_cyl, uint32_t max_cyl,
	uint32_t min_head, uint32_t max_head, std::map<int, track_info> &tracks,
	std::vector<uint8_t> &keep)
{
	/* reserve the payload arena up front so payload pointers stay stable */
	{
		uint32_t sp = 0;
		size_t need = 0;
		while (sp + 12 <= size) {
			const uint8_t *tg = data + sp;
			uint32_t tsz = be32(tg + 4);
			if (tsz < 12 || size - sp < tsz)
				break;
			if (be32(tg) == 0x44415441)
				need += be32(tg + 12);
			sp += tsz;
			if (be32(tg) == 0x44415441)
				sp += be32(tg + 12);
		}
		keep.reserve(need);
	}
	uint32_t pos = 0;
	while (pos != size) {
		if (size - pos < 12)
			return false;
		const uint8_t *tag = data + pos;
		uint32_t tsize = be32(tag + 4);
		if (tsize < 12 || size - pos < tsize)
			return false;
		uint32_t crc = be32(tag + 8);
		/* CRC is computed with the crc field zeroed: work on a scratch copy */
		std::vector<uint8_t> scratch(tag, tag + tsize);
		scratch[8] = scratch[9] = scratch[10] = scratch[11] = 0;
		if (crc32r(scratch.data(), tsize) != crc)
			return false;

		uint32_t id = be32(tag);
		if (id == 0x494d4745) { /* IMGE */
			if (tsize != 80)
				return false;
			uint32_t idx = be32(tag + 64);
			if (idx > 1000)
				return false;
			track_info &t = tracks[(int)idx];
			t.key = (int)idx;
			t.info_set = true;
			t.cylinder = be32(tag + 12);
			t.head = be32(tag + 16);
			if (t.cylinder < min_cyl || t.cylinder > max_cyl ||
				t.head < min_head || t.head > max_head)
				return false;
			t.type = be32(tag + 20);
			t.sigtype = be32(tag + 24);
			if (t.sigtype != 1)
				return false;
			t.startbit = be32(tag + 36);
			t.trackbits_v = be32(tag + 48);
			t.trackbits_flag = t.trackbits_v != 0;
			t.block_count = be32(tag + 52);
			t.track_flags = be32(tag + 60);
			if (be32(tag + 56) != 0 || t.block_count > 4096)
				return false;
		} else if (id == 0x44415441) { /* DATA */
			if (tsize != 28)
				return false;
			uint32_t idx = be32(tag + 24);
			uint32_t dsize = be32(tag + 12);
			if (dsize > (uint32_t)(size - pos - tsize))
				return false;
			if (crc32r(tag + 28, dsize) != be32(tag + 20))
				return false;
			auto it = tracks.find((int)idx);
			if (it == tracks.end()) {
				return false;
			}
			/* copy the payload so payload pointers stay valid */
			size_t o = keep.size();
			keep.resize(o + dsize);
			memcpy(keep.data() + o, tag + 28, dsize);
			it->second.payload = keep.data() + o;
			it->second.payload_size = dsize;
			pos += tsize + dsize;
			continue;
		} else if (id == 0x43415053) { /* CAPS */
			if (tsize != 12)
				return false;
		}
		pos += tsize;
	}
	return true;
}

} /* anonymous namespace */

bool parse(const uint8_t *data, size_t size, image &out)
{
	return parse(data, size, out, parse_options());
}

bool parse(const uint8_t *data, size_t size, image &out,
	const parse_options &options)
{
	if (size < 12 || memcmp(data, "CAPS", 4) != 0)
		return false;

	uint32_t min_cyl = 0, max_cyl = 0, min_head = 0, max_head = 0;
	{
		/* INFO record: scan without data handling */
		uint32_t pos = 0;
		bool found = false;
		while (pos + 12 <= size) {
			const uint8_t *tag = data + pos;
			uint32_t tsize = be32(tag + 4);
			if (tsize < 12 || pos + tsize > size)
				return false;
			std::vector<uint8_t> scratch(tag, tag + tsize);
			scratch[8] = scratch[9] = scratch[10] = scratch[11] = 0;
			if (crc32r(scratch.data(), tsize) != be32(tag + 8))
				return false;
			if (be32(tag) == 0x494e464f && tsize == 96) {
				if (!parse_info_copy(tag, min_cyl, max_cyl, min_head, max_head))
					return false;
				found = true;
				break;
			}
			pos += tsize;
			if (be32(tag) == 0x44415441)
				pos += be32(tag + 12);
		}
		if (!found)
			return false;
	}

	std::map<int, track_info> tracks;
	std::vector<uint8_t> keep;
	if (!scan_all(data, size, min_cyl, max_cyl, min_head, max_head, tracks, keep)) {
		return false;
	}

	for (auto &e : tracks) {
		track_info &t = e.second;
		if (t.info_set != (t.payload != nullptr))
			return false;
		if (!t.info_set)
			continue;
		track tr;
		if (!gen_track_impl(t, tr, options))
			return false;
		out.tracks[(int)(t.cylinder * 2 + t.head)] = std::move(tr);
	}
	out.min_cyl = (int)min_cyl;
	out.max_cyl = (int)max_cyl;
	out.min_head = (int)min_head;
	out.max_head = (int)max_head;
	return true;
}

} /* namespace ipf_own */
