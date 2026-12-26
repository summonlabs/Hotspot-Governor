// The documented rules of detection, attribution, planning and explanation, one case per promise.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "hgm/checked.hpp"
#include "hgm/engine.hpp"
#include "hgm/explanation.hpp"
#include "hgm/intervention.hpp"
#include "hgm/limits.hpp"
#include "testing.hpp"

using namespace hgm;

namespace {

struct Node {
  std::uint64_t id = 0;
  std::uint64_t region = 1;
  std::uint64_t capacity = 1000;
  std::uint64_t used = 200;
  std::uint64_t queue = 0;   // of 1000
  std::uint64_t buffer = 0;  // of 1000
  std::uint64_t offered = 0;
  std::uint64_t drops = 0;
  bool observed = true;
  TelemetryQuality quality = TelemetryQuality::Healthy;
};

struct Demand {
  std::uint64_t flow = 0;
  std::uint64_t path = 0;
  std::uint64_t bps = 0;
  Millis age = 0;
};

// A hand-made fabric whose every number the case decides.
class Scene {
 public:
  std::vector<Node> nodes;
  std::vector<std::pair<std::uint64_t, std::uint64_t>> links;
  std::vector<std::pair<std::uint64_t, std::vector<std::uint64_t>>> routes;
  std::vector<Demand> demands;
  PolicySnapshot policy;
  Millis topology_age = 0;

  TopologySnapshot topology;
  CapacitySnapshot capacity;
  SignalSnapshot signals;
  PathSnapshot paths;
  TrafficSnapshot traffic;

  Scene() {
    policy.set_id(PolicyId::from(1));
    policy.set_generation(PolicyGeneration::from(1));
    policy.set_issued_at(0);
    policy.set_ttl_ms(3600000);
  }

  Node& add(std::uint64_t id, std::uint64_t region, std::uint64_t units, std::uint64_t used) {
    Node node;
    node.id = id;
    node.region = region;
    node.capacity = units;
    node.used = used;
    nodes.push_back(node);
    return nodes.back();
  }

  // New evidence of every stream, observed at "at".
  void publish(Millis at) {
    ++generation_;
    topology = TopologySnapshot{};
    capacity = CapacitySnapshot{};
    signals = SignalSnapshot{};
    paths = PathSnapshot{};
    traffic = TrafficSnapshot{};
    std::vector<std::uint64_t> regions;
    for (const Node& node : nodes) {
      if (regions.empty() || regions.back() != node.region) regions.push_back(node.region);
    }
    std::sort(regions.begin(), regions.end());
    regions.erase(std::unique(regions.begin(), regions.end()), regions.end());
    for (const std::uint64_t region : regions) {
      static_cast<void>(topology.add_region(RegionId::from(region), "region"));
    }
    for (const Node& node : nodes) {
      const ResourceId id = ResourceId::from(node.id);
      static_cast<void>(topology.add_resource(id, RegionId::from(node.region), ResourceKind::Port));
      ResourceCapacity& entry = capacity.add(id);
      entry.capacity_units = node.capacity;
      entry.queue_limit_units = 1000;
      entry.buffer_limit_bytes = 1000;
      if (!node.observed) continue;
      ResourceSignals& sample = signals.add(id);
      sample.utilized_units = node.used;
      sample.queue_depth_units = node.queue;
      sample.buffer_used_bytes = node.buffer;
      sample.offered_bps = node.offered;
      sample.drop_units = node.drops;
      sample.confidence_ppm = 900000;
      sample.quality = node.quality;
      sample.observed_at = at;
    }
    std::uint64_t link = 0;
    for (const auto& ends : links) {
      static_cast<void>(topology.add_link(LinkId::from(++link), ResourceId::from(ends.first),
                                          ResourceId::from(ends.second)));
    }
    for (const auto& route : routes) {
      PathRecord& path = paths.add(PathId::from(route.first), FlowId{});
      for (const std::uint64_t hop : route.second) path.hops.push_back(ResourceId::from(hop));
    }
    for (const Demand& demand : demands) {
      TrafficRecord& record = traffic.add(FlowId::from(demand.flow), PathId::from(demand.path));
      record.demand_bps = demand.bps;
      record.quality = TelemetryQuality::Healthy;
      record.observed_at = at - demand.age;
    }
    topology.set_generation(TopologyGeneration::from(generation_));
    topology.set_validity(at - topology_age, 0);
    capacity.set_generation(CapacityGeneration::from(generation_));
    capacity.set_topology_generation(TopologyGeneration::from(generation_));
    capacity.set_observed_at(at);
    signals.set_generation(EvidenceGeneration::from(generation_));
    signals.set_topology_generation(TopologyGeneration::from(generation_));
    signals.set_capacity_generation(CapacityGeneration::from(generation_));
    paths.set_generation(PathGeneration::from(generation_));
    paths.set_topology_generation(TopologyGeneration::from(generation_));
    paths.set_observed_at(at);
    traffic.set_generation(TrafficGeneration::from(generation_));
    traffic.set_path_generation(PathGeneration::from(generation_));
    HGM_CHECK(topology.build().ok());
    HGM_CHECK(capacity.build().ok());
    HGM_CHECK(signals.build().ok());
    HGM_CHECK(paths.build().ok());
    HGM_CHECK(traffic.build().ok());
  }

  // Evaluates the evidence published last, however old it is.
  Decision evaluate(Millis now) {
    DecisionInput input;
    input.topology = &topology;
    input.capacity = &capacity;
    input.signals = &signals;
    input.paths = &paths;
    input.traffic = &traffic;
    input.policy = &policy;
    input.now = now;
    input.epoch = CoordinatorEpoch::from(1);
    input.boot = BootId::from(1);
    input.tracker = &engine_.tracker();
    return engine_.decide(input);
  }

  Decision step(Millis at) {
    publish(at);
    return evaluate(at);
  }

  // Three samples over two seconds: the default persistence window.
  Decision confirm(Millis start = 10000) {
    static_cast<void>(step(start));
    static_cast<void>(step(start + 1000));
    return step(start + 2000);
  }

 private:
  Engine engine_;
  std::uint64_t generation_ = 0;
};

// "count" saturated resources 1..count, each beside a healthy one with the id 100000 + n.
void add_pairs(Scene& scene, std::uint64_t count, std::uint64_t units, std::uint64_t healthy_units) {
  for (std::uint64_t i = 1; i <= count; ++i) scene.add(i, 1, units, units);
  for (std::uint64_t i = 1; i <= count; ++i) {
    scene.add(100000 + i, 1, healthy_units, healthy_units / 10);
    scene.links.emplace_back(i, 100000 + i);
  }
}

bool refused(const InterventionPlan& plan, HotspotId hotspot, const std::string& text) {
  for (const SuppressedAction& action : plan.suppressed) {
    if (action.hotspot == hotspot && action.reason.find(text) != std::string::npos) return true;
  }
  return false;
}

std::size_t count_lines(const std::string& text) {
  if (text.empty()) return 0;
  return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')) + 1;
}

bool contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

}  // namespace

// --- ratios ----------------------------------------------------------------

HGM_TEST(contract_rules, shares_of_large_capacities_are_exact) {
  HGM_CHECK_EQ(ratio_ppm(30000000000000ull, 40000000000000ull).value_or(0u), 750000u);
  HGM_CHECK_EQ(ratio_ppm(UINT64_MAX - 1, UINT64_MAX).value_or(0u), 999999u);
  HGM_CHECK_EQ(ratio_ppm(UINT64_MAX / 4, UINT64_MAX).value_or(0u), 249999u);
  HGM_CHECK_EQ(ratio_ppm(1ull << 62, 1ull << 63).value_or(0u), 500000u);

  // 40 Tbit/s per resource, stated in bit/s.
  Scene scene;
  const std::uint64_t units = 40000000000000ull;
  scene.add(1, 1, units, units / 100 * 95);
  for (std::uint64_t i = 2; i <= 8; ++i) {
    scene.add(i, 1, units, units / 5);
    scene.links.emplace_back(1, i);
  }
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.admissible_coverage_ppm, 1000000u);
  HGM_CHECK_EQ(decision.assessment.scope, CongestionScope::Localized);
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(decision.assessment.hotspots.front().share_ppm, 125000u);
}

HGM_TEST(contract_rules, a_capacity_total_beyond_the_range_is_unknown) {
  Scene scene;
  scene.add(1, 1, UINT64_MAX, 1000);
  scene.add(2, 1, UINT64_MAX, 1000).observed = false;
  scene.links.emplace_back(1, 2);
  // One half of the fabric is unobserved; a saturated sum would call that full coverage.
  HGM_CHECK_EQ(scene.step(10000).assessment.scope, CongestionScope::Unknown);
}

// --- unknown is preserved --------------------------------------------------

HGM_TEST(contract_rules, a_topology_beyond_its_age_or_of_the_future_is_unknown) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  scene.nodes.front().used = 200;
  scene.topology_age = 60000;
  HGM_CHECK_EQ(scene.step(100000).assessment.scope, CongestionScope::None);
  scene.topology_age = 60001;
  const Decision old = scene.step(101000);
  HGM_CHECK_EQ(old.assessment.scope, CongestionScope::Unknown);
  HGM_CHECK(!old.assessment.authority.granted(AuthorityDomain::Topology));
  scene.topology_age = -1;
  HGM_CHECK_EQ(scene.step(102000).assessment.scope, CongestionScope::Unknown);
}

HGM_TEST(contract_rules, a_topology_without_resources_is_unknown) {
  Scene scene;
  const Decision decision = scene.step(10000);
  HGM_CHECK_EQ(decision.assessment.scope, CongestionScope::Unknown);
}

HGM_TEST(contract_rules, a_coverage_floor_of_zero_is_no_evidence) {
  Scene scene;
  scene.add(1, 1, 1000, 200).observed = false;
  scene.add(2, 1, 1000, 200).quality = TelemetryQuality::Suspect;
  scene.links.emplace_back(1, 2);
  scene.policy.thresholds().min_coverage_ppm = 0;
  HGM_CHECK_EQ(scene.step(10000).assessment.scope, CongestionScope::Unknown);
}

HGM_TEST(contract_rules, saturation_without_a_healthy_neighbour_is_unknown) {
  Scene scene;
  scene.add(1, 1, 1000, 1000);
  scene.add(2, 1, 1000, 200).observed = false;
  for (std::uint64_t i = 3; i <= 10; ++i) scene.add(i, 1, 1000, 200);
  scene.links.emplace_back(1, 2);
  scene.links.emplace_back(2, 3);
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.saturated_count, static_cast<std::size_t>(1));
  HGM_CHECK_EQ(decision.assessment.scope, CongestionScope::Unknown);
  HGM_CHECK(decision.assessment.hotspots.empty());
  HGM_CHECK_EQ(decision.assessment.candidates.size(), static_cast<std::size_t>(1));
  HGM_CHECK(decision.plan.intents.empty());
  HGM_CHECK(refused(decision.plan, decision.assessment.candidates.front().id, "scope is unknown"));

  // The same across two regions: reaching further does not replace the comparison.
  scene.nodes[1].observed = true;
  scene.nodes[1].region = 2;
  scene.nodes[1].used = 1000;
  scene.nodes[2].observed = false;
  const Decision wider = scene.confirm(20000);
  HGM_CHECK_EQ(wider.assessment.saturated_count, static_cast<std::size_t>(2));
  HGM_CHECK_EQ(wider.assessment.scope, CongestionScope::Unknown);
}

HGM_TEST(contract_rules, used_buffer_is_an_observable_effect) {
  Scene scene;
  Node& node = scene.add(1, 1, 1000, 0);
  node.offered = 5000;
  node.buffer = 500;
  scene.add(2, 1, 1000, 200);
  scene.links.emplace_back(1, 2);
  HGM_CHECK_EQ(scene.step(10000).assessment.contradictory_count, static_cast<std::size_t>(0));
  scene.nodes.front().buffer = 0;
  HGM_CHECK_EQ(scene.step(11000).assessment.contradictory_count, static_cast<std::size_t>(1));
}

// --- persistence and severity ----------------------------------------------

HGM_TEST(contract_rules, one_sample_evaluated_often_is_one_sample) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  scene.publish(10000);
  static_cast<void>(scene.evaluate(10000));
  static_cast<void>(scene.evaluate(11000));
  static_cast<void>(scene.evaluate(12000));
  const Decision repeated = scene.evaluate(13000);
  HGM_CHECK(repeated.assessment.hotspots.empty());
  HGM_CHECK_EQ(repeated.assessment.candidates.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(repeated.assessment.candidates.front().sample_count, 1u);
  HGM_CHECK_EQ(repeated.assessment.candidates.front().persistence_ms, static_cast<Millis>(0));

  // Two newer samples complete the series, and looking at the last one again does not end it.
  static_cast<void>(scene.step(14000));
  HGM_CHECK_EQ(scene.step(15000).assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(scene.evaluate(15500).assessment.hotspots.size(), static_cast<std::size_t>(1));
}

HGM_TEST(contract_rules, a_series_from_the_future_starts_again) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  static_cast<void>(scene.step(9000000));
  // The clock is corrected by more than two hours; saturation holds for a full window afterwards.
  const Decision decision = scene.confirm(10000);
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(decision.assessment.hotspots.front().persistence_ms, static_cast<Millis>(2000));
}

HGM_TEST(contract_rules, a_short_queue_excursion_is_a_microburst) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  scene.nodes.front().used = 500;
  scene.nodes.front().queue = 950;
  const Decision first = scene.step(10000);
  HGM_CHECK_EQ(first.assessment.candidates.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(first.assessment.candidates.front().cause, SaturationCause::Microburst);
  static_cast<void>(scene.step(11000));
  const Decision lasting = scene.step(12000);
  HGM_CHECK_EQ(lasting.assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(lasting.assessment.hotspots.front().cause, SaturationCause::QueueBuildup);
}

HGM_TEST(contract_rules, a_confirmed_hotspot_has_a_severity) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  // Above the queue threshold of 85 percent, below the lowest severity band of 90 percent.
  scene.nodes.front().used = 500;
  scene.nodes.front().queue = 860;
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(decision.assessment.hotspots.front().severity, Severity::Low);
}

// --- scope -----------------------------------------------------------------

HGM_TEST(contract_rules, a_local_hotspot_stays_below_the_local_share) {
  Scene scene;
  for (std::uint64_t i = 1; i <= 8; ++i) scene.add(i, 1, 1000, i <= 2 ? 1000 : 200);
  for (std::uint64_t i = 1; i < 8; ++i) scene.links.emplace_back(i, i + 1);
  // Exactly 25 percent of the fabric.
  const Decision local = scene.confirm();
  HGM_CHECK_EQ(local.assessment.scope, CongestionScope::Localized);
  HGM_CHECK(!local.assessment.escalation_required);

  // 37.5 percent, still in one region: more than any single intent may touch.
  scene.nodes[2].used = 1000;
  const Decision wide = scene.confirm(20000);
  HGM_CHECK_EQ(wide.assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(wide.assessment.scope, CongestionScope::Regional);
  HGM_CHECK(wide.assessment.escalation_required);
  HGM_CHECK_EQ(wide.plan.intents.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(wide.plan.intents.front().kind, MitigationKind::EscalateGlobalCongestion);
  // The budget refuses local mitigation; the escalation that replaces it is not refused itself.
  HGM_CHECK(!wide.plan.authority.granted(AuthorityDomain::MitigationBudget));
  HGM_CHECK(wide.plan.intents.front().authority.granted(AuthorityDomain::MitigationBudget));
}

HGM_TEST(contract_rules, a_hotspot_beyond_the_list_still_decides_the_scope) {
  Scene scene;
  add_pairs(scene, Limits::kMaxHotspots + 4, 1000, 10000);
  // The last component spans five regions, one more than a regional hotspot may.
  for (std::uint64_t i = 0; i < 5; ++i) {
    scene.add(200000 + i, 2 + i, 1000, 1000);
    scene.links.emplace_back(200000 + i, i == 0 ? 100001 : 200000 + i - 1);
  }
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), Limits::kMaxHotspots);
  HGM_CHECK_EQ(decision.assessment.scope, CongestionScope::Global);
  HGM_CHECK(decision.assessment.escalation_required);
}

HGM_TEST(contract_rules, every_member_counts_towards_the_regions) {
  Scene scene;
  const std::uint64_t in_first = Limits::kMaxRegions;
  scene.nodes.reserve(static_cast<std::size_t>(in_first) + 8);
  for (std::uint64_t i = 1; i <= in_first + 5; ++i) {
    scene.add(i, i <= in_first ? 1 : 1 + i - in_first, 1, 1);
    if (i > 1) scene.links.emplace_back(i - 1, i);
  }
  scene.add(in_first + 6, 1, 1000000, 1000);
  scene.links.emplace_back(in_first + 5, in_first + 6);
  const Decision decision = scene.step(10000);
  HGM_CHECK_EQ(decision.assessment.candidates.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(decision.assessment.candidates.front().regions.size(), static_cast<std::size_t>(6));
  HGM_CHECK_EQ(decision.assessment.candidates.front().scope, CongestionScope::Global);
}

HGM_TEST(contract_rules, pressure_entries_beyond_the_bound_are_reported) {
  Scene scene;
  scene.add(1, 1, 1000000, 1000);
  for (std::uint64_t i = 2; i <= Limits::kMaxPressureEntries + 4; ++i) {
    scene.add(i, 1, 1, 0).quality = TelemetryQuality::Suspect;
  }
  const Decision decision = scene.step(10000);
  HGM_CHECK_EQ(decision.assessment.pressures.size(), Limits::kMaxPressureEntries);
  bool reported = false;
  for (const Diagnostic& diagnostic : decision.assessment.diagnostics) {
    if (diagnostic.code == ErrorCode::BoundExceeded && contains(diagnostic.detail, "3 entries")) {
      reported = true;
    }
  }
  HGM_CHECK(reported);
}

// --- attribution -----------------------------------------------------------

HGM_TEST(contract_rules, a_path_through_two_saturated_resources_counts_once) {
  Scene scene;
  scene.add(1, 1, 1000, 1000);
  scene.add(2, 1, 1000, 1000);
  scene.add(3, 1, 100000, 200);
  scene.links = {{1, 2}, {2, 3}};
  scene.routes = {{11, {1, 2, 3}}, {12, {2, 3}}};
  scene.demands = {Demand{21, 11, 100, 0}, Demand{22, 12, 100, 0}};
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  const Hotspot& hotspot = decision.assessment.hotspots.front();
  HGM_CHECK_EQ(hotspot.attributed_demand_bps, static_cast<std::uint64_t>(200));
  HGM_CHECK_EQ(hotspot.contributors.size(), static_cast<std::size_t>(2));
  HGM_CHECK_EQ(hotspot.contributors.front().share_ppm, 500000u);
  HGM_CHECK_EQ(hotspot.contributors.back().share_ppm, 500000u);
}

HGM_TEST(contract_rules, demand_without_a_flow_has_no_contributor) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  scene.routes = {{11, {1}}, {12, {1}}};
  scene.demands = {Demand{0, 11, 900, 0}, Demand{22, 12, 100, 0}};
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  const Hotspot& hotspot = decision.assessment.hotspots.front();
  HGM_CHECK_EQ(hotspot.contributors.size(), static_cast<std::size_t>(1));
  HGM_CHECK(hotspot.contributors.front().flow.valid());
  HGM_CHECK_EQ(hotspot.contributors.front().share_ppm, 100000u);
  HGM_CHECK_EQ(hotspot.attribution_confidence_ppm, 100000u);
  HGM_CHECK_EQ(hotspot.unattributed_demand_bps, static_cast<std::uint64_t>(900));
  HGM_CHECK_NE(hotspot.cause, SaturationCause::FanInContention);
}

HGM_TEST(contract_rules, demand_beyond_the_contributor_bound_stays_in_the_total) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  scene.routes = {{11, {1}}};
  const std::uint64_t flows = Limits::kMaxContributorAccumulators + 1;
  for (std::uint64_t i = 1; i <= flows; ++i) {
    scene.demands.push_back(Demand{i, 11, i == flows ? 1000000u : 10u, 0});
  }
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  const Hotspot& hotspot = decision.assessment.hotspots.front();
  HGM_CHECK_EQ(hotspot.attributed_demand_bps + hotspot.unattributed_demand_bps,
               static_cast<std::uint64_t>(1000000 + (flows - 1) * 10));
  HGM_CHECK(hotspot.contributors_truncated);
  HGM_CHECK(hotspot.contributors.front().share_ppm < 100u);
  HGM_CHECK_EQ(hotspot.attribution_confidence_ppm, 0u);
}

HGM_TEST(contract_rules, contributors_are_ranked_by_demand_not_by_rounded_share) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  scene.routes = {{11, {1}}};
  scene.demands = {Demand{1, 11, 1000000, 0}, Demand{2, 11, 1000001, 0},
                   Demand{3, 11, 1000000000000ull, 0}};
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  const std::vector<Contributor>& ranked = decision.assessment.hotspots.front().contributors;
  HGM_CHECK_EQ(ranked.size(), static_cast<std::size_t>(3));
  HGM_CHECK_EQ(ranked[0].flow.value(), static_cast<std::uint64_t>(3));
  HGM_CHECK_EQ(ranked[1].flow.value(), static_cast<std::uint64_t>(2));
  HGM_CHECK_EQ(ranked[2].flow.value(), static_cast<std::uint64_t>(1));
}

HGM_TEST(contract_rules, demand_beyond_the_range_gives_no_confidence) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  scene.routes = {{11, {1}}};
  scene.demands = {Demand{1, 11, UINT64_MAX, 0}, Demand{2, 11, UINT64_MAX, 600000}};
  const Decision decision = scene.confirm(1000000);
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(decision.assessment.hotspots.front().attribution_confidence_ppm, 0u);
  HGM_CHECK(!decision.assessment.authority.granted(AuthorityDomain::Attribution));
}

HGM_TEST(contract_rules, each_hotspot_states_its_own_authority) {
  // Fresh demand for one of two hotspots, once for the first and once for the second.
  for (std::uint64_t known = 1; known <= 2; ++known) {
    Scene scene;
    add_pairs(scene, 2, 1000, 100000);
    scene.routes = {{11, {known}}};
    scene.demands = {Demand{21, 11, 100, 0}};
    const Decision decision = scene.confirm();
    HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(2));
    HGM_CHECK(!decision.assessment.authority.granted(AuthorityDomain::Attribution));
    for (const Hotspot& hotspot : decision.assessment.hotspots) {
      HGM_CHECK_EQ(hotspot.authority.granted(AuthorityDomain::Attribution),
                   hotspot.saturated_resources.front().value() == known);
    }
    for (const MitigationIntent& intent : decision.plan.intents) {
      const Hotspot* hotspot = decision.assessment.find_hotspot(intent.hotspot);
      HGM_CHECK(hotspot != nullptr && intent.authority.granted(AuthorityDomain::Attribution) ==
                                          hotspot->authority.granted(AuthorityDomain::Attribution));
    }
  }

  // A confirmed hotspot beside one that has just begun, in both orders.
  for (std::size_t late = 0; late < 2; ++late) {
    Scene scene;
    add_pairs(scene, 2, 1000, 100000);
    scene.nodes[late].used = 100;
    static_cast<void>(scene.confirm());
    scene.nodes[late].used = 1000;
    const Decision decision = scene.step(13000);
    HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
    HGM_CHECK_EQ(decision.assessment.candidates.size(), static_cast<std::size_t>(1));
    HGM_CHECK(decision.assessment.hotspots.front().authority.granted(AuthorityDomain::Persistence));
    HGM_CHECK(!decision.assessment.candidates.front().authority.granted(AuthorityDomain::Persistence));
  }
}

// --- bounded mitigation ----------------------------------------------------

HGM_TEST(contract_rules, isolation_needs_drops_of_the_same_hotspot) {
  Scene scene;
  add_pairs(scene, 3, 1000, 100000);
  scene.links.emplace_back(2, 3);  // the second hotspot has two members, one of which drops
  scene.nodes[1].drops = 5;
  scene.policy.budget().allow_admission_reduction = false;
  scene.policy.budget().allow_rate_change = false;
  scene.policy.budget().allow_flow_relocation = false;
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(2));
  HGM_CHECK_EQ(decision.plan.intents.size(), static_cast<std::size_t>(1));
  const MitigationIntent& intent = decision.plan.intents.front();
  HGM_CHECK_EQ(intent.kind, MitigationKind::ResourceIsolation);
  HGM_CHECK_EQ(intent.affected_resources.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(intent.affected_resources.front().value(), static_cast<std::uint64_t>(2));
  HGM_CHECK(refused(decision.plan, decision.assessment.hotspots.front().id, "no drop evidence"));
}

HGM_TEST(contract_rules, small_shares_add_up_to_the_plan_budget) {
  Scene scene;
  // Each hotspot is 0.75 ppm of the fabric: nothing that may be rounded away.
  for (std::uint64_t i = 1; i <= 6; ++i) {
    scene.add(i, 1, 3, 3);
    scene.links.emplace_back(i, 100);
  }
  scene.add(100, 1, 3999982, 1000);
  scene.policy.budget().max_scope_share_ppm = 1;
  scene.policy.budget().max_plan_scope_share_ppm = 2;
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.fabric_capacity_units, static_cast<std::uint64_t>(4000000));
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(6));
  HGM_CHECK_EQ(decision.plan.intents.size(), static_cast<std::size_t>(2));
  HGM_CHECK_EQ(decision.plan.intents.front().scope_share_ppm, 1u);
  HGM_CHECK_EQ(decision.plan.plan_scope_share_ppm, 2u);
}

HGM_TEST(contract_rules, a_plan_needs_the_evidence_of_the_assessment) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.plan.intents.size(), static_cast<std::size_t>(1));

  // The same contents under the next generation: the live topology has moved on.
  TopologySnapshot next = scene.topology;
  next.set_generation(TopologyGeneration::from(99));
  const InterventionPlan moved =
      plan_interventions(decision.assessment, &next, &scene.capacity, &scene.policy, 12000);
  HGM_CHECK(moved.intents.empty());
  HGM_CHECK(!moved.authority.granted(AuthorityDomain::Topology));

  // Without capacity the affected share is unknown, not zero.
  const InterventionPlan blind =
      plan_interventions(decision.assessment, &scene.topology, nullptr, &scene.policy, 12000);
  HGM_CHECK(blind.intents.empty());
  HGM_CHECK(!blind.suppressed.empty());
}

HGM_TEST(contract_rules, refusals_beyond_the_list_are_counted) {
  Scene scene;
  add_pairs(scene, 30, 1000, 100000);
  scene.policy.budget().max_affected_resources = 0;
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(30));
  HGM_CHECK(decision.plan.intents.empty());
  HGM_CHECK_EQ(decision.plan.suppressed.size(), Limits::kMaxSuppressedEntries);
  // Four kinds and the summary per hotspot.
  const std::string text = explain(decision.plan);
  HGM_CHECK(contains(text, "suppressed=150"));
  HGM_CHECK(contains(text, "86 more refusals not listed"));
}

HGM_TEST(contract_rules, a_rate_budget_of_zero_permits_no_rate_intent) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  scene.nodes.front().used = 500;
  scene.nodes.front().queue = 950;
  scene.policy.budget().max_rate_delta_ppm = 0;
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.plan.intents.size(), static_cast<std::size_t>(1));
  HGM_CHECK_EQ(decision.plan.intents.front().kind, MitigationKind::AdmissionReduction);
  HGM_CHECK(refused(decision.plan, decision.assessment.hotspots.front().id, "no rate change"));
}

HGM_TEST(contract_rules, an_intent_with_a_cut_scope_says_so) {
  Scene scene;
  scene.add(1, 1, 1000, 1000);
  for (std::uint64_t i = 2; i <= 101; ++i) {
    scene.add(i, 1, 1000, 200);
    scene.links.emplace_back(1, i);
  }
  scene.routes = {{11, {1}}};
  scene.demands = {Demand{21, 11, 100, 0}};
  scene.policy.budget().max_affected_resources = 64;
  scene.policy.budget().max_scope_share_ppm = 1000000;
  scene.policy.budget().max_plan_scope_share_ppm = 1000000;
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.plan.intents.size(), static_cast<std::size_t>(1));
  const MitigationIntent& intent = decision.plan.intents.front();
  HGM_CHECK_EQ(intent.kind, MitigationKind::FlowRelocation);
  HGM_CHECK_EQ(intent.affected_resources.size(), Limits::kMaxIntentAffectedResources);
  HGM_CHECK(intent.affected_truncated);
}

HGM_TEST(contract_rules, hotspots_beyond_the_plan_budget_escalate) {
  Scene scene;
  // Three hotspots of 15 percent each; the plan may cover 40 percent.
  for (std::uint64_t i = 1; i <= 3; ++i) {
    scene.add(i, 1, 150, 150);
    scene.links.emplace_back(i, 10);
  }
  scene.add(10, 1, 550, 100);
  const Decision decision = scene.confirm();
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(3));
  HGM_CHECK(decision.plan.escalation_required);
  HGM_CHECK_EQ(decision.plan.intents.size(), static_cast<std::size_t>(1));
  HGM_CHECK(decision.plan.intents.front().escalation);
}

// --- explanation -----------------------------------------------------------

HGM_TEST(contract_rules, the_explanation_holds_the_whole_authority_vector) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  const Decision decision = scene.confirm();
  std::string text = decision.explanation;
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const std::size_t end = std::min(text.find('\n', begin), text.size());
    HGM_CHECK(end - begin <= Limits::kMaxTextBytes);
    begin = end + 1;
  }
  // Join continued lines.
  for (std::size_t at = text.find("\n    "); at != std::string::npos; at = text.find("\n    ")) {
    text.replace(at, 5, " ");
  }
  HGM_CHECK(contains(text, "\nauthority: " + decision.assessment.authority.render()));
  HGM_CHECK(contains(text, "mitigation-budget=granted"));
}

HGM_TEST(contract_rules, the_explanation_keeps_its_line_bound) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  const Decision decision = scene.confirm();
  for (std::size_t lines = 0; lines <= 12; ++lines) {
    ExplanationOptions options;
    options.max_lines = lines;
    const std::string text = explain(decision.assessment, decision.plan, options);
    HGM_CHECK(count_lines(text) <= lines);
    if (lines > 0) HGM_CHECK(contains(text, "... output truncated at the bound"));
  }
  // The hard bound holds against the options as well.
  add_pairs(scene, 90, 1000, 100000);
  scene.nodes.erase(scene.nodes.begin(), scene.nodes.begin() + 2);
  scene.links.erase(scene.links.begin());
  const Decision large = scene.confirm(20000);
  ExplanationOptions options;
  options.max_lines = 1000000;
  options.max_bytes = 100000000;
  HGM_CHECK(count_lines(explain(large.assessment, large.plan, options)) <= Limits::kMaxExplanationLines);
}

HGM_TEST(contract_rules, the_explanation_ends_where_a_line_did_not_fit) {
  Scene scene;
  add_pairs(scene, 1, 1000, 100000);
  const Decision decision = scene.confirm();
  for (std::size_t bytes = 40; bytes <= 2000; bytes += 7) {
    ExplanationOptions options;
    options.max_bytes = bytes;
    const std::string text = explain(decision.assessment, options);
    HGM_CHECK(text.size() <= bytes);
    if (contains(text, "coverage: covered=")) HGM_CHECK(contains(text, "binding: topology="));
    if (contains(text, "resources(")) HGM_CHECK(contains(text, "hotspot hs-"));
  }
}

HGM_TEST(contract_rules, the_explanation_names_thresholds_and_cut_lists) {
  Scene scene;
  scene.add(1, 1, 100000, 200);
  for (std::uint64_t i = 2; i <= 21; ++i) scene.add(i, 1, 1000, 1000).quality = TelemetryQuality::Suspect;
  scene.policy.thresholds().queue_pressure_ppm = 812300;
  const Decision decision = scene.step(10000);
  HGM_CHECK(contains(decision.explanation, "thresholds: utilization>=90.00% queue>=81.23%"));
  HGM_CHECK(contains(decision.explanation, "... 4 more not shown"));
}

HGM_TEST(contract_rules, a_long_hotspot_list_does_not_hide_the_escalation) {
  Scene scene;
  for (std::uint64_t i = 1; i <= 40; ++i) {
    scene.add(i, 1, 11, 11);
    scene.links.emplace_back(i, 100);
  }
  scene.add(100, 1, 560, 100);
  const Decision decision = scene.confirm();
  HGM_CHECK(decision.assessment.escalation_required);
  HGM_CHECK(contains(decision.explanation, "escalation: required"));
}
