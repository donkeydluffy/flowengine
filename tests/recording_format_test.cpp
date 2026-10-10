// Recording container format (src/recording/format.h): forward compatibility (NFR-COMP-003)
// - readers skip records and entries of later minor versions - and the CRC.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "recording/format.h"
#include "recording_support.h"
#include "run_support.h"

namespace {

namespace rec = fe::recording;
namespace fmt = fe::recording::detail;

std::string as_string(const std::vector<std::uint8_t>& bytes) {
  return {bytes.begin(), bytes.end()};
}

}  // namespace

TEST_CASE("CRC-32 matches the standard check value") {
  const std::string check = "123456789";
  CHECK(fmt::crc32(reinterpret_cast<const std::uint8_t*>(check.data()), check.size()) ==
        0xCBF43926U);
}

TEST_CASE("readers skip unknown records and entries of a later minor version") {
  std::vector<std::uint8_t> file = fmt::file_header();
  file[10] = 7;  // minor version 7 of the same major version
  fmt::append_record(file, fmt::Op::Metadata, fmt::encode_metadata({{"fe.platform", "test"}}));
  fmt::append_record(file, static_cast<fmt::Op>(200), {1, 2, 3, 4});  // unknown record

  fmt::ByteWriter entries;
  fmt::encode_loss(entries, 1, 100, {0, 5, rec::LossReason::QueueFull});
  // An unknown entry type with a body.
  entries.put(std::uint8_t{99});
  entries.put(std::uint64_t{2});
  entries.put(std::int64_t{110});
  entries.put(std::uint64_t{3});
  entries.put_raw("abc", 3);
  fmt::encode_trigger(entries, 3, 120, {"later", 0, 1});
  rec::ChunkInfo chunk;
  chunk.first_sequence = 1;
  chunk.last_sequence = 3;
  chunk.min_time_ns = 100;
  chunk.max_time_ns = 120;
  chunk.entries = 3;
  chunk.raw_bytes = entries.bytes().size();
  fmt::ByteWriter body;
  fmt::encode_chunk_header(body, chunk);
  body.put_raw(entries.bytes().data(), entries.bytes().size());
  fmt::append_record(file, fmt::Op::Chunk, body.bytes());

  fe_test::ScratchDir dir;
  const std::string path = dir.path() + "/future.ferec";
  fe_test::write_file(path, as_string(file));
  const auto reader = fe_test::open_recording(path);
  CHECK(reader->info().format_minor == 7);
  CHECK(reader->info().metadata_value("fe.platform") == "test");
  REQUIRE(reader->info().chunks.size() == 1);
  CHECK(reader->info().truncated);  // no footer
  CHECK(reader->info().segments[0].truncation == "no footer");
  const auto read = fe_test::read_entries(*reader);
  REQUIRE(read.size() == 2);
  CHECK(read[0].kind == rec::EntryKind::Loss);
  CHECK(read[0].loss.count == 5);
  CHECK(read[1].kind == rec::EntryKind::Trigger);
  CHECK(read[1].trigger.reason == "later");
}
