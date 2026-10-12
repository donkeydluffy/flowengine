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

TEST_CASE(
    "Debug entries (format 1.1) round-trip, and a reader that does not know them skips them") {
  rec::DebugRecord record;
  record.engine_sequence = 42;
  record.time_ns = 7;
  record.wall_time_ns = 8;
  record.action = fe::DebugAction::Stopped;
  record.run_id = 3;
  record.plan_run_id = 4;
  record.phase = fe::PhaseKind::Main;
  record.graph = "g";
  record.node = "n";
  record.edge = "a.out->n.in";
  record.stop = 5;
  record.breakpoint = 6;
  record.point = fe::StopPoint::EdgePush;
  record.step = fe::StepKind::Packet;
  record.has_packet = true;
  record.packet_id = 9;
  record.packet_sequence = 10;
  record.message = "stopped";

  const auto write = [&](std::uint8_t debug_type) {
    std::vector<std::uint8_t> file = fmt::file_header();
    fmt::append_record(file, fmt::Op::Metadata, fmt::encode_metadata({{"fe.platform", "test"}}));
    fmt::ByteWriter entries;
    fmt::encode_loss(entries, 1, 100, {0, 5, rec::LossReason::QueueFull});
    fmt::ByteWriter debug;
    fmt::encode_debug(debug, 2, 110, record);
    std::vector<std::uint8_t> bytes = debug.bytes();
    bytes[0] = debug_type;  // the entry type byte
    entries.put_raw(bytes.data(), bytes.size());
    fmt::encode_trigger(entries, 3, 120, {"after", 0, 1});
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
    return file;
  };

  fe_test::ScratchDir dir;
  const std::string path = dir.path() + "/debug.ferec";
  fe_test::write_file(path, as_string(write(static_cast<std::uint8_t>(fmt::Inner::Debug))));
  const auto reader = fe_test::open_recording(path);
  CHECK(reader->info().format_minor == 1);
  const auto read = fe_test::read_entries(*reader);
  REQUIRE(read.size() == 3);
  REQUIRE(read[1].kind == rec::EntryKind::Debug);
  const rec::DebugRecord& got = read[1].debug;
  CHECK(got.engine_sequence == 42);
  CHECK(got.action == fe::DebugAction::Stopped);
  CHECK(got.run_id == 3);
  CHECK(got.plan_run_id == 4);
  CHECK(got.phase == fe::PhaseKind::Main);
  CHECK(got.graph == "g");
  CHECK(got.node == "n");
  CHECK(got.edge == "a.out->n.in");
  CHECK(got.stop == 5);
  CHECK(got.breakpoint == 6);
  CHECK(got.point == fe::StopPoint::EdgePush);
  CHECK(got.step == fe::StepKind::Packet);
  CHECK(got.has_packet);
  CHECK(got.packet_id == 9);
  CHECK(got.packet_sequence == 10);
  CHECK(got.message == "stopped");

  // A 1.0 reader does not know type 7: the same bytes under a type this reader does not know
  // either are skipped the way a 1.0 reader skips a Debug entry, and the rest stays readable.
  const std::string old_path = dir.path() + "/unknown.ferec";
  fe_test::write_file(old_path, as_string(write(250)));
  const auto old_reader = fe_test::open_recording(old_path);
  const auto skipped = fe_test::read_entries(*old_reader);
  REQUIRE(skipped.size() == 2);
  CHECK(skipped[0].kind == rec::EntryKind::Loss);
  CHECK(skipped[1].kind == rec::EntryKind::Trigger);
}
