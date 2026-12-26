// The documented promises of the governor: admission, publisher loss, epochs
// over restarts, durable history and the authority vector.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "hgm/authority.hpp"
#include "hgm/frame.hpp"
#include "hgm/governor.hpp"
#include "hgm/limits.hpp"
#include "hgm/store.hpp"
#include "hgm/synthetic.hpp"
#include "tempdir.hpp"
#include "testing.hpp"

using namespace hgm;
using hgmt::TempDir;

namespace {

struct Session {
  GovernorConfig config;
  std::unique_ptr<Governor> governor;
  SyntheticFabric fabric;
  HelloPayload hello;
  CoordinatorEpoch epoch{};
  Sequence sequence = 1;
  Millis now = 100000;

  explicit Session(const std::filesystem::path& store_directory = {}) {
    config.node_name = "contract-governor";
    if (!store_directory.empty()) {
      StoreConfig store;
      store.directory = store_directory;
      config.store = store;
    }
    hello.publisher = PublisherId::from_name("publisher");
    hello.incarnation = Incarnation::from(1);
    hello.boot = BootId::from(11);
    hello.name = "publisher";
    boot();
  }

  // A new process lifetime of the governor over the same configuration.
  void boot() {
    governor.reset();
    governor = std::make_unique<Governor>(config);
  }

  Status enter() {
    WelcomePayload welcome;
    const Status status = governor->register_publisher(hello, now, welcome);
    if (status.ok()) epoch = welcome.epoch;
    return status;
  }

  void start() {
    HGM_CHECK(governor->recover(now).ok());
    HGM_CHECK(enter().ok());
  }

  Frame frame_of(MessageType type, std::vector<std::byte> payload, std::uint64_t generation) const {
    Provenance provenance;
    provenance.publisher = hello.publisher;
    provenance.incarnation = hello.incarnation;
    provenance.boot = hello.boot;
    provenance.epoch = epoch;
    provenance.sequence = sequence;
    provenance.generation = StreamGeneration{stream_of(type), generation};
    provenance.emitted_at = now;
    return make_frame(type, provenance, std::move(payload));
  }

  // The sequence moves on only when the frame was admitted.
  Status send(MessageType type, std::vector<std::byte> payload, std::uint64_t generation) {
    const Result<AdmissionReport> report =
        governor->admit(frame_of(type, std::move(payload), generation), now);
    if (!report.ok()) return report.status();
    ++sequence;
    return Status::success();
  }

  Status send_topology(std::uint64_t generation) {
    std::vector<std::byte> body;
    HGM_CHECK(encode_topology_payload(fabric.topology(), body).ok());
    return send(MessageType::Topology, std::move(body), generation);
  }

  Status send_capacity(const CapacitySnapshot& capacity, std::uint64_t generation) {
    std::vector<std::byte> body;
    HGM_CHECK(encode_capacity_payload(capacity, body).ok());
    return send(MessageType::Capacity, std::move(body), generation);
  }

  void send_downstream(std::uint64_t generation) {
    HGM_CHECK(send_capacity(fabric.capacity(), generation).ok());
    std::vector<std::byte> body;
    HGM_CHECK(encode_paths_payload(fabric.paths(), body).ok());
    HGM_CHECK(send(MessageType::Paths, body, generation).ok());
    HGM_CHECK(encode_policy_payload(fabric.policy(now), body).ok());
    HGM_CHECK(send(MessageType::Policy, body, generation).ok());
    HGM_CHECK(encode_signals_payload(fabric.signals(), body).ok());
    HGM_CHECK(send(MessageType::Signals, body, generation).ok());
    HGM_CHECK(encode_traffic_payload(fabric.traffic(), body).ok());
    HGM_CHECK(send(MessageType::Traffic, body, generation).ok());
  }

  void send_all(std::uint64_t generation) {
    fabric.rebuild(now, generation);
    HGM_CHECK(send_topology(generation).ok());
    send_downstream(generation);
  }

  // Publishes and evaluates once per second.
  Decision run(std::uint64_t first_generation, std::uint64_t rounds) {
    Decision decision;
    for (std::uint64_t round = 0; round < rounds; ++round) {
      now += 1000;
      send_all(first_generation + round);
      decision = governor->evaluate(now);
    }
    return decision;
  }

  PublisherState registered() const {
    const std::vector<PublisherState> all = governor->publishers();
    HGM_CHECK_EQ(all.size(), static_cast<std::size_t>(1));
    return all.empty() ? PublisherState{} : all.front();
  }
};

// The fabric's capacity plus one resource that no topology defines.
CapacitySnapshot capacity_with_a_stranger(const SyntheticFabric& fabric, std::uint64_t generation,
                                          Millis now) {
  CapacitySnapshot capacity;
  for (const ResourceCapacity& entry : fabric.capacity().entries()) {
    capacity.add(entry.resource) = entry;
  }
  ResourceCapacity& stranger = capacity.add(ResourceId::from_name("a-resource-nobody-defined"));
  stranger.capacity_units = 1000;
  stranger.usable = true;
  capacity.set_generation(CapacityGeneration::from(generation));
  capacity.set_topology_generation(fabric.topology().generation());
  capacity.set_observed_at(now);
  HGM_CHECK(capacity.build().ok());
  return capacity;
}

// From here on nothing can be written into the store: both files that a commit
// writes first are folders with something in them.
void block_store(const std::filesystem::path& directory) {
  for (const char* name : {"journal.log", "state.bin.tmp"}) {
    const std::filesystem::path path = directory / name;
    std::error_code error;
    std::filesystem::remove(path, error);
    HGM_CHECK(std::filesystem::create_directories(path / "occupied", error));
  }
}

std::string content_of(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream text;
  text << stream.rdbuf();
  return text.str();
}

void write_content(const std::filesystem::path& path, const std::string& content) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << content;
}

const AuthorityGrant* entry_of(const AuthorityVector& authority, AuthorityDomain domain) {
  for (const AuthorityGrant& grant : authority.grants()) {
    if (grant.domain == domain) return &grant;
  }
  return nullptr;
}

std::size_t stated_domains(const AuthorityVector& authority) {
  std::size_t stated = 0;
  for (std::uint8_t value = 0; value <= static_cast<std::uint8_t>(AuthorityDomain::MitigationBudget);
       ++value) {
    const AuthorityGrant* grant = entry_of(authority, static_cast<AuthorityDomain>(value));
    if (grant != nullptr && !grant->reason.empty()) ++stated;
  }
  return stated;
}

// The loss of one incarnation, as a session reports it that knows which one it served.
template <class AnyGovernor>
Status lose_incarnation(AnyGovernor& governor, const HelloPayload& session, Millis now) {
  if constexpr (requires {
                  governor.note_publisher_death(session.publisher, session.incarnation,
                                                session.boot, now);
                }) {
    return governor.note_publisher_death(session.publisher, session.incarnation, session.boot, now);
  } else {
    return governor.note_publisher_death(session.publisher, now);
  }
}

constexpr std::size_t kDomains = 12;

}  // namespace

HGM_TEST(contract_governor, a_refused_snapshot_leaves_the_previous_one_installed) {
  Session session;
  session.start();
  session.send_all(10);

  const Status refused =
      session.send_capacity(capacity_with_a_stranger(session.fabric, 11, session.now), 11);
  HGM_CHECK_EQ(refused.code(), ErrorCode::UnknownResource);

  const Decision decision = session.governor->evaluate(session.now + 1);
  HGM_CHECK_EQ(decision.binding.capacity_generation, CapacityGeneration::from(10));
  HGM_CHECK_EQ(decision.assessment.candidates.size(), static_cast<std::size_t>(1));
}

HGM_TEST(contract_governor, a_topology_without_a_former_resource_is_admitted) {
  Session session;
  session.start();
  session.send_all(10);

  // The next generation defines fewer resources than the installed evidence names.
  SyntheticConfig smaller;
  smaller.resources_per_region = 6;
  session.fabric = SyntheticFabric(smaller);
  session.fabric.rebuild(session.now, 11);
  HGM_CHECK(session.send_topology(11).ok());

  // Nothing is localized until the evidence binds the new generation.
  Decision decision = session.governor->evaluate(session.now + 1);
  HGM_CHECK_EQ(decision.assessment.scope, CongestionScope::Unknown);

  session.send_downstream(11);
  decision = session.governor->evaluate(session.now + 2);
  HGM_CHECK_EQ(decision.assessment.resource_count, static_cast<std::size_t>(24));
  HGM_CHECK_EQ(decision.assessment.candidates.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(session.governor->metrics().frames_rejected, 0ull);
}

HGM_TEST(contract_governor, evidence_before_its_topology_is_checked_when_the_topology_arrives) {
  Session session;
  session.start();
  session.fabric.rebuild(session.now, 10);
  HGM_CHECK(session.send_capacity(capacity_with_a_stranger(session.fabric, 10, session.now), 10).ok());
  HGM_CHECK(session.send_topology(10).ok());
  std::vector<std::byte> body;
  HGM_CHECK(encode_signals_payload(session.fabric.signals(), body).ok());
  HGM_CHECK(session.send(MessageType::Signals, std::move(body), 10).ok());

  const Decision decision = session.governor->evaluate(session.now + 1);
  HGM_CHECK_EQ(decision.assessment.scope, CongestionScope::Unknown);
  bool named = false;
  for (const Diagnostic& diagnostic : decision.assessment.diagnostics) {
    if (diagnostic.code == ErrorCode::UnknownResource) named = true;
  }
  HGM_CHECK(named);
}

HGM_TEST(contract_governor, the_generation_inside_a_payload_never_goes_back) {
  Session session;
  session.start();
  session.send_all(10);

  // A newer frame that carries the evidence of an older generation.
  SyntheticFabric older = session.fabric;
  older.rebuild(session.now, 3);
  HGM_CHECK_EQ(session.send_capacity(older.capacity(), 11).code(), ErrorCode::StaleGeneration);
  HGM_CHECK_EQ(session.governor->metrics().rejected_stale_generation, 1ull);

  const Decision decision = session.governor->evaluate(session.now + 1);
  HGM_CHECK_EQ(decision.binding.capacity_generation, CapacityGeneration::from(10));
}

HGM_TEST(contract_governor, a_payload_of_generation_zero_is_refused) {
  Session session;
  session.start();
  CapacitySnapshot capacity;
  for (const ResourceCapacity& entry : session.fabric.capacity().entries()) {
    capacity.add(entry.resource) = entry;
  }
  capacity.set_topology_generation(session.fabric.topology().generation());
  capacity.set_observed_at(session.now);
  HGM_CHECK(capacity.build().ok());
  HGM_CHECK(!session.send_capacity(capacity, 5).ok());
}

HGM_TEST(contract_governor, a_heartbeat_of_another_epoch_is_refused) {
  Session session;
  session.start();
  HGM_CHECK(session.governor
                ->install_epoch(session.epoch.next(), session.governor->boot(), session.now)
                .ok());
  const CoordinatorEpoch former = session.epoch;
  HGM_CHECK(session.enter().ok());
  const CoordinatorEpoch live = session.epoch;
  HGM_CHECK(former < live);

  session.now += 500;
  session.epoch = former;
  HGM_CHECK_EQ(session.send(MessageType::Heartbeat, {}, 0).code(), ErrorCode::StaleEpoch);
  session.epoch = live.next();
  HGM_CHECK_EQ(session.send(MessageType::Heartbeat, {}, 0).code(), ErrorCode::UnknownEpoch);
  HGM_CHECK_EQ(session.registered().last_seen, session.now - 500);
  HGM_CHECK_EQ(session.registered().last_sequence, 0ull);
  session.epoch = live;
  HGM_CHECK(session.send(MessageType::Heartbeat, {}, 0).ok());
}

HGM_TEST(contract_governor, another_protocol_version_is_refused) {
  Session session;
  HGM_CHECK(session.governor->recover(session.now).ok());
  session.hello.protocol_version = kFrameProtocolVersion + 1;
  HGM_CHECK_EQ(session.enter().code(), ErrorCode::UnsupportedVersion);
  HGM_CHECK(session.governor->publishers().empty());

  session.hello.protocol_version = kFrameProtocolVersion;
  HGM_CHECK(session.enter().ok());
  std::vector<std::byte> body;
  HGM_CHECK(encode_topology_payload(session.fabric.topology(), body).ok());
  Frame frame = session.frame_of(MessageType::Topology, std::move(body), 1);
  frame.header.version = static_cast<std::uint16_t>(kFrameProtocolVersion + 1);
  const Result<AdmissionReport> report = session.governor->admit(frame, session.now);
  HGM_CHECK_EQ(report.status().code(), ErrorCode::UnsupportedVersion);
}

HGM_TEST(contract_governor, a_damaged_store_is_not_taken_for_a_fresh_start) {
  TempDir dir("contract-damaged");
  const std::filesystem::path snapshot = dir.file("state.bin");
  Session session(dir.path);
  HGM_CHECK(session.governor->recover(session.now).ok());
  HGM_CHECK(
      session.governor->install_epoch(CoordinatorEpoch::from(7), BootId::from(3), session.now).ok());
  session.governor.reset();
  const std::string intact = content_of(snapshot);
  HGM_CHECK(intact.size() > 40);

  std::string flipped = intact;
  flipped.back() = static_cast<char>(flipped.back() ^ 0x55);
  std::string newer = intact;
  newer[4] = 99;
  const std::vector<std::pair<std::string, ErrorCode>> damages = {
      {flipped, ErrorCode::PersistenceCorrupt},
      {intact.substr(0, intact.size() - 5), ErrorCode::PersistenceTruncated},
      {newer, ErrorCode::PersistenceVersionUnsupported}};
  for (const auto& [content, expected] : damages) {
    write_content(snapshot, content);
    session.boot();
    HGM_CHECK_EQ(session.governor->recover(session.now).code(), expected);
    // Nothing is installed, and nothing replaces the file.
    HGM_CHECK(!session.governor->epoch().valid());
    HGM_CHECK_EQ(session.enter().code(), ErrorCode::NotStarted);
    HGM_CHECK(!session.governor->commit_durable(session.now).ok());
    HGM_CHECK(content_of(snapshot) == content);
  }

  write_content(snapshot, intact);
  session.boot();
  HGM_CHECK(session.governor->recover(session.now).ok());
  HGM_CHECK_EQ(session.governor->epoch(), CoordinatorEpoch::from(8));
}

HGM_TEST(contract_governor, no_epoch_is_handed_out_twice) {
  TempDir dir("contract-epoch");
  Session session(dir.path);
  CoordinatorEpoch former{};
  for (int run = 0; run < 3; ++run) {
    // Whoever only recovers takes no epoch away.
    session.boot();
    HGM_CHECK(session.governor->recover(session.now).ok());
    const CoordinatorEpoch prepared = session.governor->epoch();
    session.boot();
    HGM_CHECK(session.governor->recover(session.now).ok());
    HGM_CHECK_EQ(session.governor->epoch(), prepared);

    // A publisher is told this epoch, and the process ends without a commit.
    HGM_CHECK(session.enter().ok());
    HGM_CHECK_EQ(session.epoch, prepared);
    HGM_CHECK(former < session.epoch);
    former = session.epoch;
  }
}

HGM_TEST(contract_governor, an_epoch_that_cannot_be_saved_authorises_nobody) {
  TempDir dir("contract-unsaved");
  Session session(dir.path);
  HGM_CHECK(session.governor->recover(session.now).ok());
  block_store(dir.path);

  HGM_CHECK(!session.enter().ok());
  HGM_CHECK(session.governor->publishers().empty());
  const Decision decision = session.governor->evaluate(session.now);
  HGM_CHECK(!decision.assessment.authority.granted(AuthorityDomain::CoordinatorEpoch));
}

HGM_TEST(contract_governor, a_dead_publisher_is_revoked_although_the_store_fails) {
  TempDir dir("contract-loss");
  Session session(dir.path);
  session.start();
  session.fabric.rebuild(session.now, 10);
  HGM_CHECK(session.send_topology(10).ok());
  block_store(dir.path);

  // The failed save is reported, and the authority is gone all the same.
  HGM_CHECK(!session.governor->note_publisher_death(session.hello.publisher, session.now + 1).ok());
  HGM_CHECK(!session.registered().alive);
  HGM_CHECK_EQ(session.send_capacity(session.fabric.capacity(), 10).code(),
               ErrorCode::UnknownPublisher);
}

HGM_TEST(contract_governor, the_end_of_a_fenced_incarnation_spares_the_newer_one) {
  Session session;
  session.start();
  const HelloPayload former = session.hello;
  session.hello.incarnation = Incarnation::from(2);
  session.hello.boot = BootId::from(12);
  HGM_CHECK(session.enter().ok());

  // The session of the first incarnation ends only now.
  HGM_CHECK(lose_incarnation(*session.governor, former, session.now + 1).ok());
  HGM_CHECK(session.registered().alive);
  session.send_all(10);

  HGM_CHECK(lose_incarnation(*session.governor, session.hello, session.now + 2).ok());
  HGM_CHECK(!session.registered().alive);
}

HGM_TEST(contract_governor, a_sealed_refusal_is_not_replaced_by_a_grant) {
  AuthorityVector authority;
  authority.grant(AuthorityDomain::Attribution, "first hotspot");
  authority.deny(AuthorityDomain::Attribution, "second hotspot");
  authority.grant(AuthorityDomain::Attribution, "third hotspot");
  HGM_CHECK(!authority.granted(AuthorityDomain::Attribution));
  authority.seal();
  HGM_CHECK_EQ(authority.grants().size(), static_cast<std::size_t>(1));
  HGM_CHECK(!authority.granted(AuthorityDomain::Attribution));
  HGM_CHECK_EQ(authority.grants().front().reason, std::string("second hotspot"));
}

HGM_TEST(contract_governor, every_decision_states_every_domain) {
  Session session;
  HGM_CHECK(session.governor->recover(session.now).ok());
  Decision decision = session.governor->evaluate(session.now);
  HGM_CHECK_EQ(stated_domains(decision.assessment.authority), kDomains);
  HGM_CHECK(!decision.assessment.authority.granted(AuthorityDomain::PublisherIncarnation));

  HGM_CHECK(session.enter().ok());
  decision = session.run(10, 3);
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(decision.plan.intents.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(stated_domains(decision.assessment.hotspots.front().authority), kDomains);
  HGM_CHECK_EQ(stated_domains(decision.plan.authority), kDomains);
  HGM_CHECK_EQ(stated_domains(decision.plan.intents.front().authority), kDomains);
  const AuthorityGrant* publisher =
      entry_of(decision.assessment.authority, AuthorityDomain::PublisherIncarnation);
  HGM_CHECK(publisher != nullptr && publisher->granted &&
            publisher->binding.find(session.hello.publisher.hex()) != std::string::npos);

  // The evidence of a lost publisher ages out; its authority is refused at once.
  HGM_CHECK(session.governor->note_publisher_death(session.hello.publisher, session.now).ok());
  decision = session.governor->evaluate(session.now + 1);
  HGM_CHECK(!decision.assessment.authority.granted(AuthorityDomain::PublisherIncarnation));
}

HGM_TEST(contract_governor, the_explanation_shows_the_whole_authority_vector) {
  Session session;
  session.start();
  const Decision decision = session.run(10, 3);
  HGM_CHECK_EQ(decision.plan.intents.size(), static_cast<std::size_t>(1));

  // A long line goes on in the next one, which is indented.
  std::string text = decision.explanation;
  for (std::size_t at = text.find("\n    "); at != std::string::npos; at = text.find("\n    ")) {
    text.replace(at, 5, " ");
  }
  std::istringstream lines(text);
  std::string line;
  std::size_t shown = 0;
  while (std::getline(lines, line)) {
    if (line.find("authority: ") == std::string::npos) continue;
    ++shown;
    // The last domain is there, and the line does not end in the middle of it.
    const std::size_t last = line.find("mitigation-budget=");
    HGM_CHECK(last != std::string::npos);
    const std::string ending = line.substr(last);
    HGM_CHECK(ending == "mitigation-budget=granted" || ending == "mitigation-budget=denied" ||
              ending.back() == ')');
  }
  HGM_CHECK(shown >= 3);
}

HGM_TEST(contract_governor, the_number_of_evaluations_survives_a_restart) {
  TempDir dir("contract-evaluations");
  Session session(dir.path);
  session.start();
  for (int i = 0; i < 3; ++i) static_cast<void>(session.governor->evaluate(session.now + i));
  HGM_CHECK(session.governor->commit_durable(session.now + 3).ok());

  session.boot();
  HGM_CHECK(session.governor->recover(session.now + 4).ok());
  HGM_CHECK_EQ(session.governor->recovery().state.evaluations, 3ull);
  static_cast<void>(session.governor->evaluate(session.now + 5));
  HGM_CHECK(session.governor->commit_durable(session.now + 6).ok());
  HGM_CHECK_EQ(session.governor->durable_state().evaluations, 4ull);
}

HGM_TEST(contract_governor, the_history_keeps_its_configured_bound) {
  TempDir dir("contract-history");
  Session session(dir.path);
  session.start();
  static_cast<void>(session.run(10, 6));
  HGM_CHECK(session.governor->durable_state().hotspots.size() >= 3);
  HGM_CHECK(session.governor->commit_durable(session.now).ok());

  // The next run is configured with less history than the store holds.
  session.config.max_history = 1;
  session.boot();
  session.sequence = 1;
  session.start();
  static_cast<void>(session.run(20, 4));
  HGM_CHECK_EQ(session.governor->durable_state().hotspots.size(), static_cast<std::size_t>(1));

  // A run without history keeps none.
  Session forgetful;
  forgetful.config.max_history = 0;
  forgetful.boot();
  forgetful.start();
  const Decision decision = forgetful.run(10, 4);
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK(forgetful.governor->durable_state().hotspots.empty());
}

HGM_TEST(contract_governor, every_journal_record_is_counted_once) {
  TempDir dir("contract-counters");
  Session session(dir.path);
  HGM_CHECK(session.governor->recover(session.now).ok());
  HGM_CHECK(session.governor
                ->install_epoch(session.governor->epoch(), session.governor->boot(), session.now)
                .ok());
  HGM_CHECK_EQ(session.governor->metrics().journal_appends, 1ull);
  HGM_CHECK(session.enter().ok());
  HGM_CHECK(session.governor->commit_durable(session.now).ok());
  HGM_CHECK_EQ(session.governor->metrics().journal_appends, 2ull);
  HGM_CHECK(session.governor->note_publisher_death(session.hello.publisher, session.now).ok());
  HGM_CHECK_EQ(session.governor->metrics().journal_appends, 3ull);
}
