// Hotspot Governor command line tool.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "hgm/engine.hpp"
#include "hgm/error.hpp"
#include "hgm/governor.hpp"
#include "hgm/limits.hpp"
#include "hgm/synthetic.hpp"
#include "hgm/version.hpp"
#include "options.hpp"

namespace {

using namespace hgm;
using hgm_tools::OptionKind;

void print_usage(std::ostream& out) {
  out << "hgm_cli " << kVersionString << " — Hotspot Governor\n"
      << "usage:\n"
      << "  hgm_cli version\n"
      << "  hgm_cli selfcheck\n"
      << "  hgm_cli demo [--regions N] [--resources N] [--hotspots N] [--fan-in N]"
               " [--global] [--stale] [--seed N]\n";
}

struct DemoOptions {
  SyntheticConfig config{};
  bool global = false;
  bool stale = false;
  std::uint32_t evaluations = 4;
};

// Runs the full pipeline over a SYNTHETIC population, prints the resulting
// explanation and hands back the last decision. Nothing here is
// physical-network evidence.
int run_demo(const DemoOptions& options, Decision& last) {
  SyntheticFabric fabric(options.config);
  if (!fabric.build_ok()) {
    std::cerr << "population cannot be built: " << fabric.build_status().text() << "\n";
    return 2;
  }
  if (!options.config.global_congestion && fabric.saturated_resources().size() < options.config.hotspot_count) {
    std::cerr << "population cannot be built: only " << fabric.saturated_resources().size()
              << " hotspots fit\n";
    return 2;
  }
  GovernorConfig governor_config;
  governor_config.node_name = "hgm-cli";
  Governor governor(governor_config);

  WelcomePayload welcome;
  HelloPayload hello;
  hello.publisher = PublisherId::from_name("cli-publisher");
  hello.incarnation = Incarnation::from(1);
  hello.boot = BootId::from(2);
  hello.protocol_version = kFrameProtocolVersion;
  hello.name = "cli";
  const Millis base = options.config.base_time;
  Status status = governor.install_epoch(CoordinatorEpoch::from(1), BootId::from(1), base);
  if (!status.ok()) {
    std::cerr << "install_epoch failed: " << status.text() << "\n";
    return 1;
  }
  status = governor.register_publisher(hello, base, welcome);
  if (!status.ok()) {
    std::cerr << "register_publisher failed: " << status.text() << "\n";
    return 1;
  }

  const auto publish = [&](MessageType type, std::vector<std::byte> payload, std::uint64_t sequence,
                           std::uint64_t generation, Millis at) -> Status {
    Provenance provenance;
    provenance.publisher = hello.publisher;
    provenance.incarnation = hello.incarnation;
    provenance.boot = hello.boot;
    provenance.epoch = welcome.epoch;
    provenance.sequence = sequence;
    provenance.generation = StreamGeneration{stream_of(type), generation};
    provenance.emitted_at = at;
    Frame frame = make_frame(type, provenance, std::move(payload));
    Result<AdmissionReport> admitted = governor.admit(frame, at);
    if (!admitted.ok()) return admitted.status();
    return Status::success();
  };

  std::uint64_t sequence = 1;
  for (std::uint32_t round = 0; round < options.evaluations; ++round) {
    const Millis now = base + static_cast<Millis>(round) * 1000;
    const std::uint64_t generation = 10 + round;
    fabric.rebuild(now, generation);

    // Every stream is republished each round with a consistent generation, so
    // the topology the signals bind to is always the topology that is live.
    std::vector<std::byte> payload;
    status = encode_topology_payload(fabric.topology(), payload);
    if (status.ok()) status = publish(MessageType::Topology, payload, sequence++, generation, now);
    if (!status.ok()) {
      std::cerr << "topology rejected: " << status.text() << "\n";
      return 1;
    }
    status = encode_capacity_payload(fabric.capacity(), payload);
    if (status.ok()) status = publish(MessageType::Capacity, payload, sequence++, generation, now);
    if (!status.ok()) {
      std::cerr << "capacity rejected: " << status.text() << "\n";
      return 1;
    }
    status = encode_paths_payload(fabric.paths(), payload);
    if (status.ok()) status = publish(MessageType::Paths, payload, sequence++, generation, now);
    if (!status.ok()) {
      std::cerr << "paths rejected: " << status.text() << "\n";
      return 1;
    }
    status = encode_policy_payload(fabric.policy(now), payload);
    if (status.ok()) status = publish(MessageType::Policy, payload, sequence++, generation, now);
    if (!status.ok()) {
      std::cerr << "policy rejected: " << status.text() << "\n";
      return 1;
    }
    status = encode_signals_payload(fabric.signals(), payload);
    if (status.ok()) status = publish(MessageType::Signals, payload, sequence++, generation, now);
    if (!status.ok()) {
      std::cerr << "signals rejected: " << status.text() << "\n";
      return 1;
    }
    status = encode_traffic_payload(fabric.traffic(), payload);
    if (status.ok()) status = publish(MessageType::Traffic, payload, sequence++, generation, now);
    if (!status.ok()) {
      std::cerr << "traffic rejected: " << status.text() << "\n";
      return 1;
    }

    Decision decision = governor.evaluate(now + 1);
    if (round + 1 == options.evaluations) {
      std::cout << "== SYNTHETIC population: regions=" << options.config.region_count
                << " resources/region=" << options.config.resources_per_region
                << " hotspots=" << options.config.hotspot_count
                << " fan-in=" << options.config.path_fan_in
                << " global=" << (options.global ? "yes" : "no")
                << " stale=" << (options.stale ? "yes" : "no") << "\n";
      std::cout << decision.explanation << "\n";
      std::cout << "metrics: " << governor.metrics().render() << "\n";
      last = std::move(decision);
    }
  }
  return 0;
}

// Drives one population of each kind and compares the decision with the
// population it was generated from.
int run_selfcheck() {
  int result = 0;
  const auto check = [&result](const char* name, bool passed) {
    std::cout << "selfcheck " << name << ": " << (passed ? "ok" : "FAILED") << "\n";
    if (!passed) result = 1;
  };
  DemoOptions options;
  options.config.region_count = 4;
  options.config.resources_per_region = 6;
  options.config.hotspot_count = 1;
  options.config.path_fan_in = 3;

  Decision decision;
  bool ran = run_demo(options, decision) == 0;
  check("localized hotspot", ran && decision.assessment.scope == CongestionScope::Localized &&
                                 decision.assessment.hotspots.size() == 1 &&
                                 !decision.plan.intents.empty() &&
                                 !decision.assessment.escalation_required);

  options.config.hotspot_count = 0;
  ran = run_demo(options, decision) == 0;
  check("healthy fabric", ran && decision.assessment.scope == CongestionScope::None &&
                              decision.assessment.hotspots.empty() && decision.plan.intents.empty());

  options.config.hotspot_count = 1;
  options.stale = options.config.stale_evidence = true;
  ran = run_demo(options, decision) == 0;
  check("stale evidence", ran && decision.assessment.scope == CongestionScope::Unknown &&
                              decision.assessment.hotspots.empty() && decision.plan.intents.empty());

  options.stale = options.config.stale_evidence = false;
  options.global = options.config.global_congestion = true;
  ran = run_demo(options, decision) == 0;
  check("global congestion", ran && decision.assessment.scope == CongestionScope::Global &&
                                 decision.plan.intents.size() == 1 &&
                                 decision.plan.intents.front().escalation);
  return result;
}

// Success only counts when the output has reached its destination.
int finish(int result) {
  if (!hgm_tools::output_arrived()) {
    std::cerr << "the output could not be written\n";
    return result == 0 ? 1 : result;
  }
  return result;
}

int refuse(const std::string& wrong) {
  std::cerr << wrong << "\n";
  print_usage(std::cerr);
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
  if (args.empty()) {
    print_usage(std::cout);
    return finish(0);
  }

  const std::string command = args[0];
  if (command == "version") {
    const std::string wrong = hgm_tools::check_options(args, 1, {});
    if (!wrong.empty()) return refuse(wrong);
    std::cout << hgm::kProductName << " " << hgm::version_string() << "\n";
    std::cout << "durable-format=" << hgm::kDurableFormatVersion
              << " frame-protocol=" << hgm::kFrameProtocolVersion << "\n";
    return finish(0);
  }
  if (command == "selfcheck") {
    const std::string wrong = hgm_tools::check_options(args, 1, {});
    if (!wrong.empty()) return refuse(wrong);
    return finish(run_selfcheck());
  }
  if (command == "demo") {
    const std::string wrong = hgm_tools::check_options(
        args, 1,
        {{"--regions", OptionKind::Number, 1, Limits::kMaxRegions},
         {"--resources", OptionKind::Number, 1, Limits::kMaxResources},
         {"--hotspots", OptionKind::Number, 0, Limits::kMaxResources},
         {"--fan-in", OptionKind::Number, 1, Limits::kMaxPaths},
         {"--seed", OptionKind::Number},
         {"--global"},
         {"--stale"}});
    if (!wrong.empty()) return refuse(wrong);
    DemoOptions options;
    for (std::size_t i = 1; i < args.size(); ++i) {
      const std::string& flag = args[i];
      if (flag == "--global") {
        options.global = options.config.global_congestion = true;
      } else if (flag == "--stale") {
        options.stale = options.config.stale_evidence = true;
      } else {
        const std::uint64_t value = std::stoull(args[++i]);  // checked above
        if (flag == "--seed") options.config.seed = value;
        if (flag == "--regions") options.config.region_count = static_cast<std::uint32_t>(value);
        if (flag == "--resources") {
          options.config.resources_per_region = static_cast<std::uint32_t>(value);
        }
        if (flag == "--hotspots") options.config.hotspot_count = static_cast<std::uint32_t>(value);
        if (flag == "--fan-in") options.config.path_fan_in = static_cast<std::uint32_t>(value);
      }
    }
    Decision decision;
    return finish(run_demo(options, decision));
  }

  return refuse("unknown command: " + command);
}
