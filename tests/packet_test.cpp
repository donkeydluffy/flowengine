#include "flowengine/packet.h"

#include <cstdint>
#include <string>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"

#include "doctest/doctest.h"
#include "test_support.h"

TEST_CASE("packet header carries identity, epochs, timing, schema, trace and flags") {
  fe::Packet packet;
  fe::PacketHeader& header = packet.header();
  header.packet_id = 1;
  header.run_id = 2;
  header.graph_revision = 3;
  header.phase_id = 4;
  header.config_epoch = 5;
  header.membership_epoch = 6;
  header.stream_key = 7;
  header.sequence = 8;
  header.event_time_ns = 9;
  header.ingest_time_ns = 10;
  header.schema_id = 11;
  header.schema_version = 12;
  header.trace.trace_id_low = 13;
  header.flags = fe::PacketFlags::Barrier | fe::PacketFlags::Replay;

  CHECK(header.trace.valid());
  CHECK(packet.has_flag(fe::PacketFlags::Barrier));
  CHECK(packet.has_flag(fe::PacketFlags::Replay));
  CHECK_FALSE(packet.has_flag(fe::PacketFlags::EndOfStream));
  CHECK_FALSE(packet.has_flag(fe::PacketFlags::Partial));
  CHECK_FALSE(packet.has_flag(fe::PacketFlags::None));
  header.flags |= fe::PacketFlags::EndOfStream;
  CHECK(packet.has_flag(fe::PacketFlags::EndOfStream));
}

TEST_CASE("metadata stores small typed values") {
  fe::Metadata metadata;
  CHECK(metadata.set_int("exposure_us", 1500).ok());
  CHECK(metadata.set_double("gain", 1.5).ok());
  CHECK(metadata.set_bool("valid", true).ok());
  CHECK(metadata.set_string("camera", "left").ok());
  CHECK(metadata.size() == 4);

  REQUIRE(metadata.get<std::int64_t>("exposure_us") != nullptr);
  CHECK(*metadata.get<std::int64_t>("exposure_us") == 1500);
  CHECK(*metadata.get<double>("gain") == doctest::Approx(1.5));
  CHECK(*metadata.get<bool>("valid"));
  CHECK(*metadata.get<std::string>("camera") == "left");
  CHECK(metadata.get<double>("exposure_us") == nullptr);  // wrong type
  CHECK(metadata.find("missing") == nullptr);

  CHECK(metadata.set_int("exposure_us", 2000).ok());  // replace keeps size
  CHECK(metadata.size() == 4);
  CHECK(metadata.erase("gain"));
  CHECK_FALSE(metadata.erase("gain"));
  CHECK(metadata.set_int("", 1).code() == fe::StatusCode::InvalidArgument);

  fe::Metadata full;
  for (std::size_t i = 0; i < fe::Metadata::kMaxEntries; ++i) {
    REQUIRE(full.set_int("k" + std::to_string(i), 0).ok());
  }
  CHECK(full.set_int("overflow", 0).code() == fe::StatusCode::ResourceExhausted);
}

TEST_CASE("packets carry multiple payload views and copying a packet shares them") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(1024, 2, &stats);
  const fe::BufferHandle image = fe_test::make_filled(pool, 512);
  const fe::BufferHandle confidence = fe_test::make_filled(pool, 128);

  fe::Packet packet;
  REQUIRE(packet.add_payload(fe::BufferView(image)).ok());
  REQUIRE(packet.add_payload(fe::BufferView(confidence)).ok());
  CHECK(packet.add_payload(fe::BufferView{}).code() == fe::StatusCode::InvalidArgument);
  CHECK(packet.payload_count() == 2);

  const fe::Packet copy = packet;  // NOLINT(performance-unnecessary-copy-initialization)
  CHECK(copy.payload(0).data() == image.data());
  CHECK(copy.payload(1).data() == confidence.data());
  CHECK(image.use_count() == 3);
  CHECK(stats.snapshot().copies == 0);

  fe::Packet many;
  for (std::size_t i = 0; i < fe::Packet::kMaxPayloads; ++i) {
    REQUIRE(many.add_payload(fe::BufferView(image)).ok());
  }
  CHECK(many.add_payload(fe::BufferView(image)).code() == fe::StatusCode::ResourceExhausted);
}

TEST_CASE("packet_hash covers content and ignores per-run identity and the Replay flag") {
  const fe::BufferPool pool = fe_test::make_pool(256, 4);
  fe::Packet packet;
  packet.header().sequence = 4;
  packet.header().stream_key = 2;
  packet.header().event_time_ns = 1000;
  REQUIRE(packet.metadata().set_string("device", "cam0").ok());
  REQUIRE(packet.metadata().set_double("gain", 1.5).ok());
  REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 64))).ok());
  const std::uint64_t hash = fe::packet_hash(packet);

  fe::Packet stamped = packet;  // same content, other run identity
  stamped.header().packet_id = 99;
  stamped.header().run_id = 7;
  stamped.header().graph_revision = 12;
  stamped.header().config_epoch = 3;
  stamped.header().ingest_time_ns = 55;
  stamped.header().flags = fe::PacketFlags::Replay;
  CHECK(fe::packet_hash(stamped) == hash);

  fe::Packet other = packet;
  other.header().event_time_ns = 1001;
  CHECK(fe::packet_hash(other) != hash);
  other = packet;
  REQUIRE(other.metadata().set_string("device", "cam1").ok());
  CHECK(fe::packet_hash(other) != hash);
  other = packet;
  other.clear_payloads();
  REQUIRE(other.add_payload(fe::BufferView(fe_test::make_filled(pool, 63))).ok());
  CHECK(fe::packet_hash(other) != hash);
}
