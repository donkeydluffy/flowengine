// Recording container format (src/recording/format.h): forward compatibility (NFR-COMP-003)
// - readers skip records and entries of later minor versions - and the CRC.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/codec.h"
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
  CHECK(reader->info().format_minor == rec::kFormatMinor);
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

TEST_CASE("Intervention entries (format 1.2) round-trip; a Debug entry never carries one") {
  rec::DebugRecord record;
  record.action = fe::DebugAction::Replaced;
  record.graph = "g";
  record.node = "n";
  record.edge = "a.out->n.in";
  record.stop = 3;
  record.point = fe::StopPoint::EdgePush;
  record.has_packet = true;
  record.packet_id = 9;
  record.message = "replaced";
  fmt::ByteWriter intervention;
  fmt::encode_debug(intervention, 1, 100, record);
  CHECK(intervention.bytes()[0] == static_cast<std::uint8_t>(fmt::Inner::Intervention));

  const auto file_of = [](const std::vector<std::uint8_t>& entry) {
    std::vector<std::uint8_t> file = fmt::file_header();
    fmt::append_record(file, fmt::Op::Metadata, fmt::encode_metadata({{"fe.platform", "test"}}));
    rec::ChunkInfo chunk;
    chunk.first_sequence = 1;
    chunk.last_sequence = 1;
    chunk.min_time_ns = 100;
    chunk.max_time_ns = 100;
    chunk.entries = 1;
    chunk.raw_bytes = entry.size();
    fmt::ByteWriter body;
    fmt::encode_chunk_header(body, chunk);
    body.put_raw(entry.data(), entry.size());
    fmt::append_record(file, fmt::Op::Chunk, body.bytes());
    return file;
  };
  fe_test::ScratchDir dir;
  const std::string path = dir.path() + "/intervention.ferec";
  fe_test::write_file(path, as_string(file_of(intervention.bytes())));
  const auto read = fe_test::read_entries(*fe_test::open_recording(path));
  REQUIRE(read.size() == 1);
  CHECK(read[0].kind == rec::EntryKind::Debug);
  CHECK(read[0].debug.action == fe::DebugAction::Replaced);
  CHECK(read[0].debug.edge == "a.out->n.in");
  CHECK(read[0].debug.packet_id == 9);

  // As a 1.1 reader sees it under the Debug type: an action it does not know is corrupt, which
  // is why interventions have a type of their own (1.1 readers skip it).
  std::vector<std::uint8_t> as_debug = intervention.bytes();
  as_debug[0] = static_cast<std::uint8_t>(fmt::Inner::Debug);
  const std::string corrupt = dir.path() + "/corrupt.ferec";
  fe_test::write_file(corrupt, as_string(file_of(as_debug)));
  const auto reader = fe_test::open_recording(corrupt);
  CHECK(reader->read_all().status().code() == fe::StatusCode::DataLoss);
  // And a Debug action under the Intervention type is refused the same way.
  record.action = fe::DebugAction::Stopped;
  fmt::ByteWriter stopped;
  fmt::encode_debug(stopped, 1, 100, record);
  std::vector<std::uint8_t> as_intervention = stopped.bytes();
  as_intervention[0] = static_cast<std::uint8_t>(fmt::Inner::Intervention);
  const std::string mismatch = dir.path() + "/mismatch.ferec";
  fe_test::write_file(mismatch, as_string(file_of(as_intervention)));
  CHECK(fe_test::open_recording(mismatch)->read_all().status().code() == fe::StatusCode::DataLoss);
}

TEST_CASE("Membership records and FreezePoint epochs (format 1.3); 1.2 recordings still read") {
  rec::RecordedMembership membership;
  membership.graph = "rig";
  membership.graph_revision = 12;
  membership.plan_run_id = 3;
  membership.phase = fe::PhaseKind::Main;
  membership.membership_epoch = 4;
  membership.time_ns = 99;
  fe::ArtifactInfo artifact;
  artifact.id = 1;
  artifact.name = "model";
  artifact.type = "test.model";
  artifact.phase = fe::PhaseKind::Main;
  artifact.producer_node = "map";
  artifact.config_epoch = 2;
  fe::FreezePoint freeze;
  freeze.run_id = 3;
  freeze.barrier_id = 7;
  freeze.barrier_name = "fe.finalize";
  freeze.graph = "rig";
  freeze.graph_revision = 12;
  freeze.config_epoch = 2;
  freeze.membership_epoch = 4;
  freeze.participants = {"map"};
  freeze.snapshot_location = "a/b";
  artifact.freeze = freeze;
  fmt::ByteWriter entry;
  fmt::encode_artifact(entry, 1, 100, artifact);

  // `minor`: the file header's minor version. A 1.2 writer wrote no Membership record and no
  // Membership Epoch after an Artifact entry's freeze point.
  const auto file_of = [&](std::uint8_t minor, const std::vector<std::uint8_t>& artifact_entry,
                           bool with_membership) {
    std::vector<std::uint8_t> file = fmt::file_header();
    file[10] = minor;
    fmt::append_record(file, fmt::Op::Metadata, fmt::encode_metadata({{"fe.platform", "test"}}));
    if (with_membership) {
      fmt::append_record(file, fmt::Op::Membership, fmt::encode_membership(membership));
    }
    rec::ChunkInfo chunk;
    chunk.first_sequence = 1;
    chunk.last_sequence = 1;
    chunk.min_time_ns = 100;
    chunk.max_time_ns = 100;
    chunk.entries = 1;
    chunk.raw_bytes = artifact_entry.size();
    fmt::ByteWriter body;
    fmt::encode_chunk_header(body, chunk);
    body.put_raw(artifact_entry.data(), artifact_entry.size());
    fmt::append_record(file, fmt::Op::Chunk, body.bytes());
    return file;
  };

  fe_test::ScratchDir dir;
  const std::string current = dir.path() + "/current.ferec";
  fe_test::write_file(current, as_string(file_of(3, entry.bytes(), true)));
  const auto reader = fe_test::open_recording(current);
  CHECK(reader->info().format_minor == 3);
  REQUIRE(reader->info().memberships.size() == 1);
  const rec::RecordedMembership& got = reader->info().memberships[0];
  CHECK(got.graph == "rig");
  CHECK(got.graph_revision == 12);
  CHECK(got.plan_run_id == 3);
  CHECK(got.phase == fe::PhaseKind::Main);
  CHECK(got.membership_epoch == 4);
  CHECK(got.time_ns == 99);
  auto read = fe_test::read_entries(*reader);
  REQUIRE(read.size() == 1);
  REQUIRE(read[0].artifact.freeze.has_value());
  CHECK(read[0].artifact.freeze->membership_epoch == 4);
  CHECK(read[0].artifact.freeze->participants == std::vector<std::string>{"map"});

  // The 1.3 Artifact body is the 1.2 body plus the trailing epoch, which 1.2 readers skip
  // (they do not require an entry body to be consumed). A 1.2 recording: no Membership
  // record, and Artifact entries without the epoch.
  std::vector<std::uint8_t> old_entry = entry.bytes();
  old_entry.resize(old_entry.size() - sizeof(std::uint64_t));
  const std::uint64_t body_length = old_entry.size() - fmt::kInnerHeaderBytes;
  std::memcpy(old_entry.data() + fmt::kInnerHeaderBytes - sizeof body_length, &body_length,
              sizeof body_length);
  const std::string old = dir.path() + "/old.ferec";
  fe_test::write_file(old, as_string(file_of(2, old_entry, false)));
  const auto old_reader = fe_test::open_recording(old);
  CHECK(old_reader->info().format_minor == 2);
  CHECK(old_reader->info().memberships.empty());
  read = fe_test::read_entries(*old_reader);
  REQUIRE(read.size() == 1);
  REQUIRE(read[0].artifact.freeze.has_value());
  CHECK(read[0].artifact.freeze->membership_epoch == 0);
  CHECK(read[0].artifact.freeze->config_epoch == 2);
  CHECK(read[0].artifact.freeze->snapshot_location == "a/b");
  CHECK(read[0].artifact.freeze->participants == std::vector<std::string>{"map"});
}

TEST_CASE(
    "Source records (format 1.5) round-trip, and a reader that does not know them skips "
    "them") {
  rec::RecordedGraphSource source;
  source.graph = "rig";
  source.graph_revision = 12;
  source.source_revision = 3;
  source.membership_epoch = 4;
  rec::RecordedMembership membership;
  membership.graph = "rig";
  membership.graph_revision = 12;
  membership.membership_epoch = 4;
  // `minor`: the file header's minor version; `source_op`: the op the Source record is written
  // with (none: a 1.4 writer wrote none).
  const auto file_of = [&](std::uint8_t minor, std::optional<std::uint8_t> source_op) {
    std::vector<std::uint8_t> file = fmt::file_header();
    file[10] = minor;
    fmt::append_record(file, fmt::Op::Metadata, fmt::encode_metadata({{"fe.platform", "test"}}));
    if (source_op.has_value()) {
      fmt::append_record(file, static_cast<fmt::Op>(*source_op), fmt::encode_source(source));
    }
    fmt::append_record(file, fmt::Op::Membership, fmt::encode_membership(membership));
    fmt::ByteWriter entries;
    fmt::encode_trigger(entries, 1, 100, {"after", 0, 1});
    rec::ChunkInfo chunk;
    chunk.first_sequence = 1;
    chunk.last_sequence = 1;
    chunk.min_time_ns = 100;
    chunk.max_time_ns = 100;
    chunk.entries = 1;
    chunk.raw_bytes = entries.bytes().size();
    fmt::ByteWriter body;
    fmt::encode_chunk_header(body, chunk);
    body.put_raw(entries.bytes().data(), entries.bytes().size());
    fmt::append_record(file, fmt::Op::Chunk, body.bytes());
    return file;
  };
  // What every reader reads of these files besides the Source record.
  const auto check_rest = [](const rec::RecordingReader& reader) {
    CHECK(reader.info().metadata_value("fe.platform") == "test");
    REQUIRE(reader.info().memberships.size() == 1);
    CHECK(reader.info().memberships[0].membership_epoch == 4);
  };

  fe_test::ScratchDir dir;
  const std::string current = dir.path() + "/current.ferec";
  fe_test::write_file(current, as_string(file_of(5, static_cast<std::uint8_t>(fmt::Op::Source))));
  const auto reader = fe_test::open_recording(current);
  CHECK(reader->info().format_minor == 5);
  REQUIRE(reader->info().sources.size() == 1);
  const rec::RecordedGraphSource& got = reader->info().sources[0];
  CHECK(got.graph == "rig");
  CHECK(got.graph_revision == 12);
  CHECK(got.source_revision == 3);
  CHECK(got.membership_epoch == 4);
  check_rest(*reader);
  auto read = fe_test::read_entries(*reader);
  REQUIRE(read.size() == 1);
  CHECK(read[0].trigger.reason == "after");

  // A 1.4 reader does not know op 11: the same record under an op this reader does not know
  // either is skipped the way a 1.4 reader skips a Source record, and the rest stays readable.
  const std::string unknown = dir.path() + "/unknown.ferec";
  fe_test::write_file(unknown, as_string(file_of(5, std::uint8_t{250})));
  const auto old_reader = fe_test::open_recording(unknown);
  CHECK(old_reader->info().sources.empty());
  check_rest(*old_reader);
  read = fe_test::read_entries(*old_reader);
  REQUIRE(read.size() == 1);
  CHECK(read[0].trigger.reason == "after");

  // A 1.4 recording has no Source record.
  const std::string old = dir.path() + "/old.ferec";
  fe_test::write_file(old, as_string(file_of(4, std::nullopt)));
  const auto reader_of_old = fe_test::open_recording(old);
  CHECK(reader_of_old->info().format_minor == 4);
  CHECK(reader_of_old->info().sources.empty());
  check_rest(*reader_of_old);
  CHECK(fe_test::read_entries(*reader_of_old).size() == 1);
}

TEST_CASE("A format 1.5 recording written before 1.6 reads unchanged") {
  // tests/fixtures/recording-1.5: `flowengine run examples/basic_graph/basic_plan.json
  // --record ... --record-level payload` of the SDK before format 1.6 (no Codec record, no
  // explicit capacity: "fe.policy.max_total_bytes" = 0 meant unbounded).
  const auto reader = fe_test::open_recording(std::string(FE_TEST_FIXTURES) + "/recording-1.5");
  const rec::RecordingInfo& info = reader->info();
  CHECK(info.format_major == 1);
  CHECK(info.format_minor == 5);
  CHECK(!info.truncated);
  CHECK(info.codecs.empty());
  CHECK(info.metadata_value("fe.policy.compression") == "none");
  CHECK(info.metadata_value("fe.policy.max_total_bytes") == "0");
  CHECK(info.packets == 30);
  CHECK(info.entries == 48);
  CHECK(info.channels.size() == 5);
  REQUIRE(info.graphs.size() == 1);
  CHECK(info.graphs[0].name == "basic_graph");
  CHECK(info.memberships.size() == 1);
  CHECK(info.statistic("packets_recorded") == 30);
  for (const rec::ChunkInfo& chunk : info.chunks) {
    CHECK(chunk.compression == 0);
  }
  const auto entries = fe_test::read_entries(*reader);
  CHECK(entries.size() == 48);
  CHECK(std::count_if(entries.begin(), entries.end(), [](const rec::RecordingEntry& entry) {
          return entry.kind == rec::EntryKind::Packet && entry.packet.packet != nullptr;
        }) == 30);
}

TEST_CASE(
    "Codec records (format 1.6) round-trip; a 1.5 reader skips them; compressed chunks are "
    "checked against their raw length") {
  // A chunk of one Trigger entry, stored through `codec` (null = plain), with `raw_bytes` in
  // its header.
  fmt::ByteWriter entries;
  fmt::encode_trigger(entries, 1, 100, {"after", 0, 1});
  const std::vector<std::uint8_t>& raw = entries.bytes();
  const auto file_of = [&](std::uint8_t codec_op, bool compress, std::uint64_t raw_bytes,
                           bool damage) {
    std::vector<std::uint8_t> file = fmt::file_header();
    fmt::append_record(file, fmt::Op::Metadata, fmt::encode_metadata({{"fe.platform", "test"}}));
    fmt::append_record(file, static_cast<fmt::Op>(codec_op),
                       fmt::encode_codec({rec::kLzChunkCodecId, false, "fe.lz", 1}));
    std::vector<std::uint8_t> stored = raw;
    if (compress) {
      REQUIRE(fe::lz_codec()->encode(raw.data(), raw.size(), stored).ok());
    }
    if (damage) {
      stored[0] = 7;  // no such fe.lz mode
    }
    rec::ChunkInfo chunk;
    chunk.first_sequence = 1;
    chunk.last_sequence = 1;
    chunk.min_time_ns = 100;
    chunk.max_time_ns = 100;
    chunk.entries = 1;
    chunk.compression = compress ? rec::kLzChunkCodecId : 0;
    chunk.raw_bytes = raw_bytes;
    fmt::ByteWriter body;
    fmt::encode_chunk_header(body, chunk);
    body.put_raw(stored.data(), stored.size());
    fmt::append_record(file, fmt::Op::Chunk, body.bytes());
    return file;
  };
  const auto codec_op = static_cast<std::uint8_t>(fmt::Op::Codec);
  fe_test::ScratchDir dir;
  const auto open = [&](const std::string& name, const std::vector<std::uint8_t>& file) {
    const std::string path = dir.path() + "/" + name + ".ferec";
    fe_test::write_file(path, as_string(file));
    return fe_test::open_recording(path);
  };

  const auto reader = open("current", file_of(codec_op, true, raw.size(), false));
  REQUIRE(reader->info().codecs.size() == 1);
  CHECK(reader->info().codecs[0].name == "fe.lz");
  CHECK(reader->info().codecs[0].version == 1);
  auto read = fe_test::read_entries(*reader);
  REQUIRE(read.size() == 1);
  CHECK(read[0].trigger.reason == "after");

  // A 1.5 reader does not know op 12; under an op this reader does not know either, the record
  // is skipped and an uncompressed chunk reads as before.
  const auto skipped = open("unknown", file_of(250, false, raw.size(), false));
  CHECK(skipped->info().codecs.empty());
  REQUIRE(fe_test::read_entries(*skipped).size() == 1);

  // A compressed chunk that does not decode, or decodes to another length than its header
  // says, is DataLoss; the decoder's bound is that length.
  CHECK(open("damaged", file_of(codec_op, true, raw.size(), true))->read_all().status().code() ==
        fe::StatusCode::DataLoss);
  CHECK(open("short", file_of(codec_op, true, raw.size() - 1, false))->read_all().status().code() ==
        fe::StatusCode::DataLoss);
  CHECK(open("long", file_of(codec_op, true, raw.size() + 1, false))->read_all().status().code() ==
        fe::StatusCode::DataLoss);
  // A header that claims more than the writer ever compresses (1 GiB) is refused before
  // anything is allocated: a file of N bytes cannot make the reader allocate 255 N.
  const fe::Status huge =
      open("huge", file_of(codec_op, true, std::uint64_t{1} << 31U, false))->read_all().status();
  CHECK(huge.code() == fe::StatusCode::DataLoss);
  CHECK(huge.message().find("raw bytes, more than") != std::string::npos);

  // A Codec record of a role a later minor version adds is skipped, not corrupt.
  std::vector<std::uint8_t> later = file_of(250, false, raw.size(), false);
  fmt::ByteWriter role;
  role.put(std::uint32_t{1500});
  role.put(std::uint8_t{9});
  role.put_text("acme.sign");
  role.put(std::uint32_t{1});
  fmt::append_record(later, fmt::Op::Codec, role.bytes());
  const auto skipping = open("later_role", later);
  CHECK(skipping->info().codecs.empty());
  CHECK(fe_test::read_entries(*skipping).size() == 1);
}
