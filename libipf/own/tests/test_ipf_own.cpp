/* Standalone parser regressions and binary snapshot for differential tests.
 * Build: c++ -std=c++11 ipf_own.cpp tests/test_ipf_own.cpp -o test_ipf_own
 * No arguments: synthetic tests. One IPF path: snapshot on stdout.
 */
#include "../ipf_own.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

using bytes = std::vector<uint8_t>;

static void check(bool condition, const char *message)
{
	if (!condition) throw std::runtime_error(message);
}

static void be(bytes &v, uint32_t n)
{
	for (int i = 24; i >= 0; i -= 8) v.push_back(uint8_t(n >> i));
}

static uint32_t crc32(const bytes &v)
{
	uint32_t crc = ~0u;
	for (uint8_t b : v) {
		crc ^= b;
		for (int i = 0; i < 8; ++i)
			crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
	}
	return ~crc;
}

static void chunk(bytes &out, const char *name, const bytes &payload)
{
	bytes v(name, name + 4);
	be(v, uint32_t(payload.size() + 12)); be(v, 0);
	v.insert(v.end(), payload.begin(), payload.end());
	uint32_t crc = crc32(v);
	for (int i = 0; i < 4; ++i) v[8 + i] = uint8_t(crc >> (24 - 8 * i));
	out.insert(out.end(), v.begin(), v.end());
}

static void raw(bytes &v, uint32_t count)
{
	v.push_back(0x81); be(v, count);
	v.insert(v.end(), count / 8, 0xaa);
}

static bytes fixture(uint32_t start, bool weak, bool gap, uint32_t gap_bits = 32,
	bool structured_gap = false, bool raw_prefix = false, bool raw_ones = false)
{
	bytes info, imge, desc, stream, result, data, gap_stream;
	const uint32_t inf[] = {1,2,1,0x5adc1234,0,0,0,0,0,0,0,0,2,0,0,0,1,0,0,0,0};
	uint32_t count = gap ? 96 + gap_bits : 128;
	const uint32_t img[] = {0,0,2,1,(count + 7) / 8,start / 8,start,count,0,count,1,0,0,1,0,0,0};
	for (uint32_t n : inf) be(info, n);
	for (uint32_t n : img) be(imge, n);
	if (weak) {
		if (raw_prefix) raw(stream, 32);
		else { stream.push_back(0x82); be(stream, 16); stream.insert(stream.end(), 2, 0); }
		stream.push_back(0x85); be(stream, 8);
		// Encoded zero data must resume with a clock after the weak field.
		stream.push_back(0x82); be(stream, 40); stream.insert(stream.end(), 5, 0);
	} else raw(stream, gap ? 96 : 128);
	if (raw_ones) std::fill(stream.begin() + 5, stream.end(), 0xff);
	stream.push_back(0);
	if (structured_gap) gap_stream = {0x21,8,0x22,8,0,0x22,8,0x4e,0};
	const uint32_t block[] = {gap ? 96u : 128u,gap ? gap_bits : 0u,
		structured_gap ? 32u : 0u,1,1,structured_gap ? 5u : 4u,0x4e,uint32_t(32 + gap_stream.size())};
	for (uint32_t n : block) be(desc, n);
	desc.insert(desc.end(), gap_stream.begin(), gap_stream.end());
	desc.insert(desc.end(), stream.begin(), stream.end());
	be(data, uint32_t(desc.size())); be(data, uint32_t(desc.size() * 8));
	be(data, crc32(desc)); be(data, 1);
	chunk(result, "CAPS", {}); chunk(result, "INFO", info);
	chunk(result, "IMGE", imge); chunk(result, "DATA", data);
	result.insert(result.end(), desc.begin(), desc.end());
	return result;
}

static void regressions()
{
	ipf_own::parse_options options;
	options.update_overlap = false;
	options.preserve_bit_length = true;
	for (bool raw_prefix : {false,true}) for (uint32_t start : {0u, 88u}) {
		bytes data = fixture(start, true, false, 32, false, raw_prefix);
		ipf_own::image img;
		check(ipf_own::parse(data.data(), data.size(), img, options), "weak fixture rejected");
		const auto &tr = img.tracks.at(0);
		check(tr.bitlen == 128 && tr.start_bit == start, "track coordinates");
		check(tr.weak && tr.weak_ranges.size() == 1, "weak range count");
		check(tr.weak_ranges[0].start == (start + 32) % 128 &&
			tr.weak_ranges[0].size == 16, "weak range coordinates");
		for (uint32_t i = 0; i < 128; ++i) {
			uint32_t position = (start + i) % 128;
			uint8_t expected = i >= 32 && i < 48 ? 2 : uint8_t((i & 1) == 0);
			check(tr.cells[position] == expected, "weak cells are not contiguous or damage strong data");
		}
		check(tr.blocks.size() == 1 && tr.blocks[0].data_start == start &&
			tr.blocks[0].data_size == 128, "block coordinates");
	}
	for (uint32_t gap_bits : {32u,64u}) {
		bytes data = fixture(0, false, true, gap_bits, true);
		ipf_own::image img;
		check(ipf_own::parse(data.data(), data.size(), img, options), "multi-sample gap rejected");
		const auto &tr = img.tracks.at(0);
		for (uint32_t i = 0; i < gap_bits; ++i) {
			uint32_t word = i < 16 ? 0xaaaau : 0x9254u; // MFM 00 then looping 4e
			check(tr.cells[96 + i] == ((word >> (15 - i % 16)) & 1), "fixed gap sample hides or scales wrong loop");
		}
	}
	bytes data = fixture(0, false, false, 32, false, false, true);
	ipf_own::image raw;
	check(ipf_own::parse(data.data(), data.size(), raw, options), "raw mark ring rejected");
	check(std::all_of(raw.tracks.at(0).cells.begin(), raw.tracks.at(0).cells.end(),
		[](uint8_t b){return b == 1;}), "MFM fixup changed raw mark bits");
	data = fixture(3, false, true);
	ipf_own::image read, write;
	check(ipf_own::parse(data.data(), data.size(), read), "legacy parse rejected gap fixture");
	check(ipf_own::parse(data.data(), data.size(), write, options), "write parse rejected gap fixture");
	const auto &r = read.tracks.at(0), &w = write.tracks.at(0);
	check(w.overlap_bit == 115 && w.overlap == 14, "non-byte-aligned splice lost");
	check(w.blocks[0].gap_start == 99 && w.blocks[0].gap_before == 16 &&
		w.blocks[0].gap_after == 16, "gap split lost");
	for (uint32_t i = 0; i < 128; ++i)
		check((r.cells[i] ^ w.cells[i]) == (i >= 115 && i < 118 ? 1 : 0), "NOUPDATE changes cells away from splice");
	data = fixture(3, false, true, 31);
	ipf_own::image rounded, exact;
	check(ipf_own::parse(data.data(), data.size(), rounded), "legacy non-byte track");
	check(ipf_own::parse(data.data(), data.size(), exact, options), "exact non-byte track");
	check(rounded.tracks.at(0).bitlen == 128 && exact.tracks.at(0).bitlen == 127,
		"TRKBIT compatibility");
	check(exact.tracks.at(0).blocks[0].gap_size == 31 &&
		rounded.tracks.at(0).blocks[0].gap_size == 32, "TRKBIT final gap padding");
	data.back() ^= 1;
	ipf_own::image bad;
	check(!ipf_own::parse(data.data(), data.size(), bad, options), "bad payload CRC accepted");
	std::cout << "IPF parser: contiguous/wrapping weak fields, MFM after weak, exact splice/TRKBIT, legacy read compatibility, CRC OK\n";
}

static void le(uint32_t n)
{
	for (int i = 0; i < 32; i += 8) std::cout.put(char(n >> i));
}

static void snapshot(const char *path)
{
	std::ifstream f(path, std::ios::binary);
	check(bool(f), "cannot open IPF");
	bytes data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
	ipf_own::image img;
	ipf_own::parse_options options;
	options.update_overlap = false;
	options.preserve_bit_length = true;
	check(ipf_own::parse(data.data(), data.size(), img, options), "native IPF parse failed");
	le(uint32_t(img.tracks.size()));
	for (const auto &entry : img.tracks) {
		const auto &t = entry.second;
		for (uint32_t n : {uint32_t(entry.first),t.density_type,uint32_t(t.bitlen),
			t.start_bit,uint32_t(t.overlap_bit),uint32_t(t.byte_timing.size()),
			uint32_t(t.blocks.size()),uint32_t(t.weak_ranges.size()),uint32_t(t.cells.size())}) le(n);
		std::cout.write(reinterpret_cast<const char *>(t.cells.data()), t.cells.size());
		for (uint32_t n : t.byte_timing) le(n);
		for (const auto &b : t.blocks)
			for (uint32_t n : {b.descriptor_data,b.descriptor_gap,b.data_size,b.gap_size,
				b.data_start,b.gap_start,b.gap_before,b.gap_after,b.before_mode,b.after_mode,
				b.cell_type,b.encoding}) le(n);
		for (const auto &w : t.weak_ranges) { le(w.start); le(w.size); }
	}
}

int main(int argc, char **argv)
{
	try {
		if (argc == 1) regressions();
		else if (argc == 2) snapshot(argv[1]);
		else throw std::runtime_error("usage: test_ipf_own [image.ipf]");
		return 0;
	} catch (const std::exception &e) {
		std::cerr << e.what() << '\n'; return 1;
	}
}
