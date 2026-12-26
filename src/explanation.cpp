// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "hgm/explanation.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace hgm {
namespace {

class LineWriter {
 public:
  explicit LineWriter(const ExplanationOptions& options) : options_(options) {
    options_.max_lines = std::min(options_.max_lines, Limits::kMaxExplanationLines);
  }

  // A text above the bound of one line is continued on the next line, never cut silently.
  void line(const std::string& text) {
    std::size_t begin = 0;
    do {
      std::string piece = begin == 0 ? std::string() : std::string("    ");
      std::size_t count = text.size() - begin;
      const std::size_t room = Limits::kMaxTextBytes - piece.size();
      if (count > room) count = break_point(text, begin, room);
      piece.append(text, begin, count);
      if (!push(std::move(piece))) return;
      begin += count;
      if (begin < text.size() && text[begin] == ' ') ++begin;
    } while (begin < text.size());
  }

  // Renders the collected lines and, when anything was dropped, guarantees the
  // truncation marker is present in full within the byte bound. The marker is
  // never itself clipped, and the result never exceeds max_bytes.
  std::string finish() {
    const std::string note = "... output truncated at the bound";
    std::string out;
    if (options_.max_lines == 0) return out;
    if (truncated_) {
      // The marker needs a line and its bytes; whole lines make room for it.
      while (!lines_.empty() &&
             (lines_.size() >= options_.max_lines || bytes_ + note.size() > options_.max_bytes)) {
        bytes_ -= lines_.back().size() + 1;
        lines_.pop_back();
      }
    }
    out.reserve(bytes_ + note.size() + 16);
    for (const std::string& entry : lines_) {
      out.append(entry);
      out.push_back('\n');
    }
    if (!out.empty()) out.pop_back();
    if (truncated_) {
      if (note.size() > options_.max_bytes) {
        out.assign(note.substr(0, options_.max_bytes));
        return out;
      }
      if (!out.empty()) out.push_back('\n');
      out.append(note);
    }
    return out;
  }

  std::size_t line_count() const noexcept { return lines_.size(); }

 private:
  // Takes one bounded line. Once a line did not fit, nothing that follows is taken either: a later,
  // shorter line would stand below a heading it does not belong to.
  bool push(std::string text) {
    if (truncated_ || lines_.size() >= options_.max_lines ||
        bytes_ + text.size() + 1 > options_.max_bytes) {
      truncated_ = true;
      return false;
    }
    bytes_ += text.size() + 1;
    lines_.push_back(std::move(text));
    return true;
  }

  // Number of bytes from "begin" that go onto a line with "room" bytes: up to the last space of its
  // second half, otherwise up to the last whole UTF-8 character.
  static std::size_t break_point(const std::string& text, std::size_t begin, std::size_t room) {
    const std::size_t space = text.rfind(' ', begin + room);
    if (space != std::string::npos && space > begin + room / 2) return space - begin;
    std::size_t end = begin + room;
    while (end > begin + 1 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u) --end;
    return end - begin;
  }

  ExplanationOptions options_;
  std::vector<std::string> lines_;
  std::size_t bytes_ = 0;
  bool truncated_ = false;
};

// Renders parts-per-million as a percentage with two decimals:
// 1,000,000 ppm -> "100.00%", 980,000 ppm -> "98.00%".
std::string ppm_text(std::uint32_t ppm) {
  const std::uint32_t scaled = ppm / 100u;  // hundredths of a percent
  std::string out = std::to_string(scaled / 100u);
  out.push_back('.');
  const std::uint32_t fraction = scaled % 100u;
  if (fraction < 10u) out.push_back('0');
  out.append(std::to_string(fraction));
  out.push_back('%');
  return out;
}

void render_binding(LineWriter& writer, const EvidenceBinding& binding) {
  std::string text = "binding: topology=";
  text.append(binding.topology.hex());
  text.append(" gen=");
  text.append(std::to_string(binding.topology_generation.value()));
  text.append(" capacity=");
  text.append(binding.capacity.hex());
  text.append(" gen=");
  text.append(std::to_string(binding.capacity_generation.value()));
  text.append(" signals=");
  text.append(binding.signals.hex());
  text.append(" gen=");
  text.append(std::to_string(binding.signals_generation.value()));
  text.append(" paths=");
  text.append(binding.paths.hex());
  text.append(" gen=");
  text.append(std::to_string(binding.path_generation.value()));
  text.append(" traffic=");
  text.append(binding.traffic.hex());
  text.append(" gen=");
  text.append(std::to_string(binding.traffic_generation.value()));
  text.append(" policy=");
  text.append(binding.policy.hex());
  text.append(" gen=");
  text.append(std::to_string(binding.policy_generation.value()));
  writer.line(text);
}

void render_thresholds(LineWriter& writer, const Thresholds& thresholds) {
  writer.line("thresholds: utilization>=" + ppm_text(thresholds.saturation_utilization_ppm) +
              " queue>=" + ppm_text(thresholds.queue_pressure_ppm) +
              " buffer>=" + ppm_text(thresholds.buffer_pressure_ppm) +
              " confidence>=" + ppm_text(thresholds.min_confidence_ppm) +
              " coverage>=" + ppm_text(thresholds.min_coverage_ppm) +
              " persistence_ms>=" + std::to_string(thresholds.persistence_window_ms) +
              " samples>=" + std::to_string(thresholds.min_persistence_samples) +
              " local_share<=" + ppm_text(thresholds.max_local_share_ppm) +
              " local_regions<=" + std::to_string(thresholds.max_local_regions) +
              " regional_regions<=" + std::to_string(thresholds.max_regional_regions) +
              " global_share>=" + ppm_text(thresholds.global_share_ppm) +
              " attribution_confidence>=" + ppm_text(thresholds.min_attribution_confidence_ppm) +
              " dominant_share>=" + ppm_text(thresholds.dominant_contributor_ppm));
}

void render_hotspot(LineWriter& writer, const Hotspot& hotspot, bool confirmed,
                    const ExplanationOptions& options) {
  std::string head = confirmed ? "hotspot " : "candidate ";
  head.append(hotspot.key);
  head.append(" scope=");
  head.append(to_string(hotspot.scope));
  head.append(" cause=");
  head.append(to_string(hotspot.cause));
  head.append(" severity=");
  head.append(to_string(hotspot.severity));
  head.append(" persistence_ms=");
  head.append(std::to_string(hotspot.persistence_ms));
  head.append(" samples=");
  head.append(std::to_string(hotspot.sample_count));
  head.append(" share=");
  head.append(ppm_text(hotspot.share_ppm));
  head.append(" regions=");
  head.append(std::to_string(hotspot.regions.size()));
  if (hotspot.saturated_truncated) head.append(" resources_truncated=yes");
  writer.line(head);

  std::string resources = "  resources(" + std::to_string(hotspot.saturated_count) + "):";
  for (std::size_t i = 0; i < hotspot.saturated_resources.size() && i < 8; ++i) {
    resources.push_back(' ');
    resources.append(hotspot.saturated_resources[i].hex());
  }
  if (hotspot.saturated_count > 8) resources.append(" ...");
  writer.line(resources);

  std::string peaks = "  peaks: utilization=" + ppm_text(hotspot.peak_utilization_ppm) +
                      " queue=" + ppm_text(hotspot.peak_queue_ppm) +
                      " buffer=" + ppm_text(hotspot.peak_buffer_ppm) +
                      " pressure=" + ppm_text(hotspot.peak_pressure_ppm);
  writer.line(peaks);

  std::string neighbours = "  healthy_neighbours(" + std::to_string(hotspot.healthy_neighbor_count) + "):";
  if (hotspot.healthy_neighbors.empty()) {
    neighbours.append(" none observed");
  } else {
    for (std::size_t i = 0; i < hotspot.healthy_neighbors.size() && i < options.max_neighbors; ++i) {
      neighbours.push_back(' ');
      neighbours.append(hotspot.healthy_neighbors[i].hex());
    }
    if (hotspot.healthy_neighbor_count > std::min(hotspot.healthy_neighbors.size(), options.max_neighbors)) {
      neighbours.append(" ...");
    }
  }
  writer.line(neighbours);

  std::string contributors = "  contributors(" + std::to_string(hotspot.contributor_count) +
                             ") attribution_confidence=" + ppm_text(hotspot.attribution_confidence_ppm) +
                             ":";
  if (hotspot.contributors.empty()) {
    contributors.append(" none");
  } else {
    for (std::size_t i = 0; i < hotspot.contributors.size() && i < options.max_contributors; ++i) {
      const Contributor& contributor = hotspot.contributors[i];
      contributors.append(" flow=");
      contributors.append(contributor.flow.hex());
      contributors.append("/path=");
      contributors.append(contributor.path.hex());
      contributors.append("@");
      contributors.append(ppm_text(contributor.share_ppm));
    }
    if (hotspot.contributors_truncated || hotspot.contributors.size() > options.max_contributors) {
      contributors.append(" ...");
    }
  }
  writer.line(contributors);

  std::string demand = "  demand: attributed_bps=" + std::to_string(hotspot.attributed_demand_bps) +
                       " unattributed_bps=" + std::to_string(hotspot.unattributed_demand_bps);
  writer.line(demand);

  std::string remediation = "  remediation=";
  remediation.append(to_string(hotspot.remediation));
  if (!hotspot.suppression_reason.empty()) {
    remediation.append(" reason=");
    remediation.append(hotspot.suppression_reason);
  }
  writer.line(remediation);

  if (options.include_authority) {
    writer.line("  authority: " + hotspot.authority.render());
  }
}

void render_assessment(LineWriter& writer, const FabricAssessment& assessment,
                       const ExplanationOptions& options) {
  writer.line(std::string("verdict: ") + std::string(to_string(assessment.scope)) +
              " — " + assessment.scope_reason);
  render_binding(writer, assessment.binding);
  writer.line("coverage: covered=" + ppm_text(assessment.coverage_ppm) +
              " admissible=" + ppm_text(assessment.admissible_coverage_ppm) +
              " capacity=" + ppm_text(assessment.capacity_coverage_ppm) +
              " resources=" + std::to_string(assessment.resource_count) +
              " observed=" + std::to_string(assessment.observed_count) +
              " admissible=" + std::to_string(assessment.admissible_count) +
              " saturated=" + std::to_string(assessment.saturated_count) +
              " contradictory=" + std::to_string(assessment.contradictory_count) +
              " stale=" + std::to_string(assessment.stale_signal_count));
  writer.line("capacity: fabric=" + std::to_string(assessment.fabric_capacity_units) +
              " covered=" + std::to_string(assessment.covered_capacity_units) +
              " admissible=" + std::to_string(assessment.admissible_capacity_units) +
              " saturated=" + std::to_string(assessment.saturated_capacity_units) +
              " global_share=" + ppm_text(assessment.global_share_ppm));
  render_thresholds(writer, assessment.thresholds);
  // Ahead of the hotspots: a long list of them must not push the escalation out of the bound.
  if (assessment.escalation_required) {
    writer.line("escalation: required — " + assessment.escalation_reason);
  } else {
    writer.line("escalation: not required");
  }

  writer.line("hotspots=" + std::to_string(assessment.hotspots.size()) +
              " candidates=" + std::to_string(assessment.candidates.size()));
  for (const Hotspot& hotspot : assessment.hotspots) {
    render_hotspot(writer, hotspot, true, options);
  }
  for (const Hotspot& candidate : assessment.candidates) {
    render_hotspot(writer, candidate, false, options);
  }

  if (!assessment.pressures.empty()) {
    writer.line("pressures:");
    for (std::size_t i = 0; i < assessment.pressures.size() && i < options.max_pressures; ++i) {
      const ResourcePressure& pressure = assessment.pressures[i];
      std::string text = "  ";
      text.append(pressure.resource.hex());
      text.append(" util=");
      text.append(ppm_text(pressure.utilization_ppm));
      text.append(" queue=");
      text.append(ppm_text(pressure.queue_ppm));
      text.append(" buffer=");
      text.append(ppm_text(pressure.buffer_ppm));
      text.append(" quality=");
      text.append(to_string(pressure.quality));
      text.append(pressure.saturated ? " saturated" : "");
      text.append(pressure.contradictory ? " contradictory" : "");
      text.append(!pressure.admissible && !pressure.contradictory ? " inadmissible" : "");
      writer.line(text);
    }
    if (assessment.pressures.size() > options.max_pressures) {
      writer.line("  ... " + std::to_string(assessment.pressures.size() - options.max_pressures) +
                  " more not shown");
    }
  }

  if (!assessment.suppressed.empty()) {
    writer.line("suppressed:");
    for (const SuppressedAction& action : assessment.suppressed) {
      writer.line(std::string("  ") + std::string(to_string(action.kind)) + " " + action.hotspot.hex() +
                  " — " + action.reason);
    }
  }

  if (!assessment.diagnostics.empty()) {
    writer.line("diagnostics:");
    for (const Diagnostic& diagnostic : assessment.diagnostics) {
      writer.line(std::string("  ") + std::string(to_string(diagnostic.code)) + " — " +
                  diagnostic.detail);
    }
  }

  if (options.include_authority) {
    writer.line("authority: " + assessment.authority.render());
  }
}

void render_plan(LineWriter& writer, const InterventionPlan& plan,
                 const ExplanationOptions& options) {
  render_binding(writer, plan.binding);
  writer.line("intents=" + std::to_string(plan.intents.size()) +
              " suppressed=" + std::to_string(plan.suppressed.size() + plan.suppressed_omitted) +
              " rejected=" + std::to_string(plan.rejected_intent_count) +
              " plan_scope=" + ppm_text(plan.plan_scope_share_ppm));
  if (plan.escalation_required) {
    writer.line("escalation: required — " + plan.escalation_reason);
  }
  for (const MitigationIntent& intent : plan.intents) {
    std::string head = "intent " + intent.id.hex() + " kind=" + std::string(to_string(intent.kind));
    head.append(" hotspot=");
    head.append(intent.hotspot.hex());
    head.append(" scope=");
    head.append(to_string(intent.hotspot_scope));
    head.append(" severity=");
    head.append(to_string(intent.severity));
    head.append(" scope_share=");
    head.append(ppm_text(intent.scope_share_ppm));
    if (intent.rate_delta_ppm != 0) {
      head.append(" rate_delta_ppm=");
      head.append(std::to_string(intent.rate_delta_ppm));
    }
    writer.line(head);
    std::string affected = "  affected: resources=" + std::to_string(intent.affected_resources.size()) +
                           " paths=" + std::to_string(intent.affected_paths.size()) +
                           " flows=" + std::to_string(intent.affected_flows.size()) +
                           (intent.affected_truncated ? " truncated=yes" : "");
    writer.line(affected);
    if (!intent.rationale.empty()) writer.line("  rationale: " + intent.rationale);
    if (options.include_authority) writer.line("  authority: " + intent.authority.render());
  }
  if (!plan.suppressed.empty()) {
    writer.line("suppressed:");
    for (const SuppressedAction& action : plan.suppressed) {
      writer.line(std::string("  ") + std::string(to_string(action.kind)) + " " + action.hotspot.hex() +
                  " — " + action.reason);
    }
    if (plan.suppressed_omitted > 0) {
      writer.line("  ... " + std::to_string(plan.suppressed_omitted) + " more refusals not listed");
    }
  }
  if (options.include_authority) writer.line("authority: " + plan.authority.render());
}

}  // namespace

std::string explain(const FabricAssessment& assessment, const ExplanationOptions& options) {
  LineWriter writer(options);
  render_assessment(writer, assessment, options);
  return writer.finish();
}

std::string explain(const InterventionPlan& plan, const ExplanationOptions& options) {
  LineWriter writer(options);
  render_plan(writer, plan, options);
  return writer.finish();
}

std::string explain(const FabricAssessment& assessment, const InterventionPlan& plan,
                    const ExplanationOptions& options) {
  // One writer, one line budget and one byte budget across both sections, so
  // the truncation marker can never be clipped by a nested budget.
  LineWriter writer(options);
  render_assessment(writer, assessment, options);
  writer.line("-- plan --");
  render_plan(writer, plan, options);
  return writer.finish();
}

}  // namespace hgm
