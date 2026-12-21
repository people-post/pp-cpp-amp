// Fuzz targets that feed a decoder several pieces in a row (datagrams to an endpoint, frames to a mux, MSH messages to a
// handshake) read their input as records: a flags byte, a little-endian u16 length, and that many bytes. A record that
// claims more bytes than are left takes what is left. The seed maker writes seeds in the same form (JoinRecords).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pp::amp::fuzz {

struct FuzzRecord {
  uint8_t flags = 0;
  std::span<const uint8_t> bytes;
};

/** At most `max_records` records, in order; fewer when the input ends. */
inline std::vector<FuzzRecord> SplitRecords(const uint8_t* data, size_t size, size_t max_records = 32) {
  std::vector<FuzzRecord> out;
  size_t at = 0;
  while (out.size() < max_records && size - at >= 3) {
    FuzzRecord record;
    record.flags = data[at];
    const size_t want = static_cast<size_t>(data[at + 1]) | (static_cast<size_t>(data[at + 2]) << 8);
    at += 3;
    const size_t take = want < size - at ? want : size - at;
    record.bytes = std::span<const uint8_t>(data + at, take);
    at += take;
    out.push_back(record);
  }
  return out;
}

/** The input SplitRecords reads back as `records` (each at most 65535 bytes). */
inline std::vector<uint8_t> JoinRecords(const std::vector<std::pair<uint8_t, std::vector<uint8_t>>>& records) {
  std::vector<uint8_t> out;
  for (const auto& [flags, bytes] : records) {
    const size_t n = bytes.size() < 0xffff ? bytes.size() : 0xffff;
    out.push_back(flags);
    out.push_back(static_cast<uint8_t>(n & 0xff));
    out.push_back(static_cast<uint8_t>(n >> 8));
    out.insert(out.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(n));
  }
  return out;
}

} // namespace pp::amp::fuzz
