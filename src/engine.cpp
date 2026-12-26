// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "hgm/engine.hpp"

#include <cstddef>
#include <cstdint>
#include <utility>

#include "hgm/authority.hpp"
#include "hgm/provenance.hpp"

namespace hgm {

namespace {

// The finding that the evidence alone allows: it names the publisher
// incarnation it came from, or it does not.
AuthorityGrant publishers_named_by(const DecisionInput& input) {
  AuthorityGrant finding;
  finding.domain = AuthorityDomain::PublisherIncarnation;
  std::size_t supplied = 0;
  std::size_t named = 0;
  const auto consider = [&finding, &supplied, &named](const auto* snapshot) {
    if (snapshot == nullptr) return;
    ++supplied;
    const Provenance& source = snapshot->provenance();
    if (!source.publisher.valid() || !source.incarnation.valid()) return;
    ++named;
    if (finding.binding.empty()) {
      finding.binding = "publisher=" + source.publisher.hex() + " inc=" + source.incarnation.hex();
    }
  };
  consider(input.topology);
  consider(input.capacity);
  consider(input.signals);
  consider(input.paths);
  consider(input.traffic);
  consider(input.policy);
  finding.granted = supplied > 0 && named == supplied;
  finding.reason = supplied == 0       ? "no evidence supplied"
                   : finding.granted   ? "evidence names its publisher"
                                       : "evidence names no publisher incarnation";
  return finding;
}

// A decision states every authority domain. A domain that the evaluation never
// reached is refused with that reason instead of being left out.
void state_every_domain(AuthorityVector& authority, const AuthorityGrant& publishers) {
  constexpr std::uint8_t kLast = static_cast<std::uint8_t>(AuthorityDomain::MitigationBudget);
  for (std::uint8_t value = 0; value <= kLast; ++value) {
    const auto domain = static_cast<AuthorityDomain>(value);
    bool stated = false;
    for (const AuthorityGrant& grant : authority.grants()) {
      if (grant.domain == domain) stated = true;
    }
    if (stated) continue;
    if (domain != AuthorityDomain::PublisherIncarnation) {
      authority.deny(domain, "not reached");
    } else if (publishers.granted) {
      authority.grant(domain, publishers.reason, publishers.binding);
    } else {
      authority.deny(domain, publishers.reason, publishers.binding);
    }
  }
  authority.seal();
}

}  // namespace

Decision Engine::decide(const DecisionInput& input) {
  return decide(input, publishers_named_by(input));
}

Decision Engine::decide(const DecisionInput& input, const AuthorityGrant& publishers) {
  Decision decision;
  decision.evaluated_at = input.now;
  decision.assessment = detect(input);
  state_every_domain(decision.assessment.authority, publishers);
  for (Hotspot& hotspot : decision.assessment.hotspots) {
    state_every_domain(hotspot.authority, publishers);
  }
  for (Hotspot& candidate : decision.assessment.candidates) {
    state_every_domain(candidate.authority, publishers);
  }
  decision.plan = plan_interventions(decision.assessment, input.topology, input.capacity,
                                     input.policy, input.now);
  decision.binding = decision.assessment.binding;

  if (config_.include_explanation) {
    decision.explanation = explain(decision.assessment, decision.plan, config_.explanation);
  }

  ++evaluations_;
  metrics_.count(metrics_.evaluations);
  metrics_.count(metrics_.hotspots_confirmed, decision.assessment.hotspots.size());
  metrics_.count(metrics_.candidates_observed, decision.assessment.candidates.size());
  metrics_.count(metrics_.interventions_planned, decision.plan.intents.size());
  metrics_.count(metrics_.interventions_suppressed, decision.plan.suppressed.size());
  for (const MitigationIntent& intent : decision.plan.intents) {
    if (intent.escalation) metrics_.count(metrics_.escalations);
  }
  return decision;
}

}  // namespace hgm
