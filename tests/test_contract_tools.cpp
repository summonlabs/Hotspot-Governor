// The programs, the benchmark and the synthetic fabric do what the README says.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <hgm/engine.hpp>
#include <hgm/synthetic.hpp>

#include "hgm/limits.hpp"
#include "hgm/transport.hpp"
#include "process.hpp"
#include "tempdir.hpp"
#include "testing.hpp"

#if defined(_WIN32)
  #include <windows.h>
#endif

namespace {

using namespace hgm;

#if defined(HGM_CLI_EXE) || defined(HGM_BENCH_EXE)
struct Run {
  int code = -1;
  std::string text;
};

Run run(const std::string& program, const std::vector<std::string>& args) {
  hgmt::TempDir dir("tools-run");
  hgmt::ChildProcess process;
  HGM_CHECK(process.spawn(program, args, dir.file("out.txt")));
  Run result;
  result.code = process.wait();
  result.text = hgmt::read_text(dir.file("out.txt"));
  return result;
}

// Runs a program whose standard output refuses every write.
int run_without_output(const std::string& program, const std::vector<std::string>& args) {
#if defined(_WIN32)
  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = sizeof(attributes);
  attributes.bInheritHandle = TRUE;
  const HANDLE read_only = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         &attributes, OPEN_EXISTING, 0, nullptr);
  HGM_CHECK(read_only != INVALID_HANDLE_VALUE);
  std::string command = "\"" + program + "\"";
  for (const std::string& argument : args) command += " \"" + argument + "\"";
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = read_only;
  startup.hStdOutput = read_only;
  startup.hStdError = read_only;
  PROCESS_INFORMATION info{};
  const BOOL created = ::CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info);
  ::CloseHandle(read_only);
  HGM_CHECK(created != 0);
  ::WaitForSingleObject(info.hProcess, INFINITE);
  DWORD code = 0;
  ::GetExitCodeProcess(info.hProcess, &code);
  ::CloseHandle(info.hThread);
  ::CloseHandle(info.hProcess);
  return static_cast<int>(code);
#else
  hgmt::ChildProcess process;
  HGM_CHECK(process.spawn(program, args, "/dev/full"));
  return process.wait();
#endif
}
#endif

#if defined(HGM_COORDINATOR_EXE) && defined(HGM_PUBLISHER_EXE)
// Waits until the coordinator serves or has ended. True when it serves.
bool serves(const hgmt::ChildProcess& process, const std::filesystem::path& log) {
  for (unsigned attempt = 0; attempt < 1500; ++attempt) {
    if (hgmt::file_contains(log, "READY port=")) return true;
    if (!process.running()) return hgmt::file_contains(log, "READY port=");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

bool ends(const hgmt::ChildProcess& process, unsigned attempts = 1500) {
  for (unsigned attempt = 0; attempt < attempts; ++attempt) {
    if (!process.running()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

// A command line that has to be refused before the program does anything.
void check_refused(const char* program, const std::vector<std::string>& args) {
  hgmt::TempDir dir("tools-refused");
  hgmt::ChildProcess process;
  HGM_CHECK(process.spawn(program, args, dir.file("out.txt")));
  std::string line;
  for (const std::string& argument : args) line += " " + argument;
  for (unsigned attempt = 0; attempt < 1500 && process.running(); ++attempt) {
    if (hgmt::file_contains(dir.file("out.txt"), "READY port=")) HGM_FAIL("accepted:" + line);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (process.running()) HGM_FAIL("still running:" + line);
  if (process.wait() != 2) HGM_FAIL("not refused as a wrong command line:" + line);
}

std::vector<std::string> publisher_args(const std::string& port, const std::string& name,
                                        const std::vector<std::string>& extra) {
  std::vector<std::string> args = {"--host", "127.0.0.1", "--port",  port, "--name", name,
                                   "--incarnation", "1",  "--boot", "1"};
  args.insert(args.end(), extra.begin(), extra.end());
  return args;
}
#endif

}  // namespace

// --- hgm_cli ----------------------------------------------------------------
#if defined(HGM_CLI_EXE)

HGM_TEST(contract_tools, the_command_line_tool_refuses_what_it_cannot_do) {
  const std::vector<std::vector<std::string>> wrong = {
      {"demo", "--regions", "1x"},      {"demo", "--regions", "0"},
      {"demo", "--hotspots", " 1"},     {"demo", "--fan-in", ""},
      {"demo", "--resources"},          {"demo", "--seed", "18446744073709551616"},
      {"demo", "--stale", "--stale"},   {"demo", "--regions", "4", "--regions", "5"},
      {"demo", "extra"},                {"version", "extra"},
      {"selfcheck", "--global"},        {"demo", "--hotspots", "500"},
      {"demo", "--regions", "65536", "--resources", "1048576"}};
  for (const std::vector<std::string>& args : wrong) {
    const Run result = run(HGM_CLI_EXE, args);
    std::string line;
    for (const std::string& argument : args) line += " " + argument;
    if (result.code != 2) HGM_FAIL("not refused:" + line);
  }
}

HGM_TEST(contract_tools, the_demo_answers_for_the_population_it_was_asked_for) {
  const Run localized = run(HGM_CLI_EXE, {"demo", "--regions", "4", "--resources", "8", "--hotspots",
                                          "1", "--fan-in", "4"});
  HGM_CHECK_EQ(localized.code, 0);
  HGM_CHECK(localized.text.find("localized") != std::string::npos);
  const Run stale = run(HGM_CLI_EXE, {"demo", "--stale"});
  HGM_CHECK_EQ(stale.code, 0);
  HGM_CHECK(stale.text.find("unknown") != std::string::npos);
  // Another seed is another population.
  const Run first = run(HGM_CLI_EXE, {"demo", "--seed", "4294967297"});
  const Run second = run(HGM_CLI_EXE, {"demo", "--seed", "4294967298"});
  HGM_CHECK_EQ(first.code, 0);
  HGM_CHECK_EQ(second.code, 0);
  HGM_CHECK_NE(first.text, second.text);
}

HGM_TEST(contract_tools, the_selfcheck_compares_every_kind_of_answer) {
  const Run result = run(HGM_CLI_EXE, {"selfcheck"});
  HGM_CHECK_EQ(result.code, 0);
  for (const char* line : {"selfcheck localized hotspot: ok", "selfcheck healthy fabric: ok",
                           "selfcheck stale evidence: ok", "selfcheck global congestion: ok"}) {
    if (result.text.find(line) == std::string::npos) HGM_FAIL(std::string("missing: ") + line);
  }
}

HGM_TEST(contract_tools, output_that_cannot_be_written_is_a_failure) {
  HGM_CHECK_NE(run_without_output(HGM_CLI_EXE, {"version"}), 0);
  HGM_CHECK_NE(run_without_output(HGM_CLI_EXE, {"demo"}), 0);
}

#endif

// --- hgm_bench --------------------------------------------------------------
#if defined(HGM_BENCH_EXE)

HGM_TEST(contract_tools, the_benchmark_reports_what_went_wrong) {
  HGM_CHECK_EQ(run(HGM_BENCH_EXE, {"--quick", "--rounds"}).code, 2);
  HGM_CHECK_NE(run_without_output(HGM_BENCH_EXE, {"--quick"}), 0);
  const Run quick = run(HGM_BENCH_EXE, {"--quick"});
  HGM_CHECK_EQ(quick.code, 0);
  HGM_CHECK(quick.text.find("rejected=0") != std::string::npos);
  HGM_CHECK(quick.text.find("FAILED") == std::string::npos);
}

#endif

// --- hgm_coordinator and hgm_publisher --------------------------------------
#if defined(HGM_COORDINATOR_EXE) && defined(HGM_PUBLISHER_EXE)

HGM_TEST(contract_tools, the_coordinator_refuses_a_wrong_command_line) {
  const std::vector<std::vector<std::string>> wrong = {
      {"--port", "65536"},          {"--port", "0x"},
      {"--port", "-1"},             {"--port"},
      {"--state-dir", ""},          {"--state-dir"},
      {"--exit-after-evals", "3x"}, {"--max-connections", "0"},
      {"--max-connections", "513"}, {"--evaluate-every", "0"},
      {"--host", ""},               {"--port", "0", "--port", "0"},
      {"--state-dirs", "x"},        {"extra"}};
  for (const std::vector<std::string>& args : wrong) check_refused(HGM_COORDINATOR_EXE, args);
}

HGM_TEST(contract_tools, the_publisher_refuses_a_wrong_command_line) {
  const std::vector<std::vector<std::string>> wrong = {
      {"--name", "x"},          {"--port", "65537"},
      {"--port", "0"},          {"--port", "1", "--mode", "globl"},
      {"--port", "1", "--evidence", "old"},
      {"--port", "1", "--incarnation", "0"},
      {"--port", "1", "--force-epoch", "0"},
      {"--port", "1", "--regions", "4294967300"},
      {"--port", "1", "--hotspots", "500"},
      {"--port", "1", "--rounds", "18446744073709551615"},
      {"--port", "1", "--round", "1"}};
  for (const std::vector<std::string>& args : wrong) check_refused(HGM_PUBLISHER_EXE, args);
}

HGM_TEST(contract_tools, every_admitted_frame_gets_its_evaluation) {
  hgmt::TempDir dir("tools-evals");
  const std::filesystem::path log = dir.file("coordinator.log");
  hgmt::ChildProcess coordinator;
  // Six rounds are sixteen frames, and all of them are needed.
  HGM_CHECK(coordinator.spawn(HGM_COORDINATOR_EXE,
                              {"--port", "0", "--state-dir", dir.file("state").string(),
                               "--exit-after-evals", "16"},
                              log));
  HGM_CHECK(serves(coordinator, log));
  hgmt::ChildProcess publisher;
  HGM_CHECK(publisher.spawn(HGM_PUBLISHER_EXE,
                            publisher_args(hgmt::extract_field(log, "READY", "port"), "quick",
                                           {"--rounds", "6"}),
                            dir.file("publisher.log")));
  HGM_CHECK_EQ(publisher.wait(), 0);
  if (!ends(coordinator, 500)) HGM_FAIL("the coordinator still waits: " + hgmt::read_text(log));
  HGM_CHECK_EQ(coordinator.wait(), 0);
  HGM_CHECK(hgmt::file_contains(log, "EVAL n=16 "));
  HGM_CHECK(!hgmt::file_contains(log, "EVAL n=17 "));
  HGM_CHECK(hgmt::file_contains(log, "COMMIT ok"));
}

HGM_TEST(contract_tools, published_rounds_confirm_the_hotspot) {
  hgmt::TempDir dir("tools-hotspot");
  const std::filesystem::path log = dir.file("coordinator.log");
  hgmt::ChildProcess coordinator;
  HGM_CHECK(coordinator.spawn(HGM_COORDINATOR_EXE, {"--port", "0"}, log));
  HGM_CHECK(serves(coordinator, log));
  hgmt::ChildProcess publisher;
  // Longer than the persistence window of two seconds.
  HGM_CHECK(publisher.spawn(HGM_PUBLISHER_EXE,
                            publisher_args(hgmt::extract_field(log, "READY", "port"), "steady",
                                           {"--rounds", "16", "--interval-ms", "200"}),
                            dir.file("publisher.log")));
  HGM_CHECK_EQ(publisher.wait(), 0);
  if (!hgmt::wait_for_line(log, "scope=localized hotspots=1 ", 100)) {
    HGM_FAIL("no confirmed hotspot: " + hgmt::read_text(log));
  }
}

HGM_TEST(contract_tools, a_refused_frame_is_reported_by_the_publisher) {
  hgmt::TempDir dir("tools-refusal");
  const std::filesystem::path log = dir.file("coordinator.log");
  hgmt::ChildProcess coordinator;
  HGM_CHECK(coordinator.spawn(HGM_COORDINATOR_EXE, {"--port", "0"}, log));
  HGM_CHECK(serves(coordinator, log));
  const std::string port = hgmt::extract_field(log, "READY", "port");
  const auto publish = [&](const std::string& name, const std::vector<std::string>& extra) {
    hgmt::ChildProcess publisher;
    HGM_CHECK(publisher.spawn(HGM_PUBLISHER_EXE, publisher_args(port, name, extra), dir.file(name)));
    return publisher.wait();
  };
  HGM_CHECK_EQ(publish("first", {"--rounds", "2", "--start-generation", "5"}), 0);
  // The live topology has generation 5; the same generation again is refused.
  HGM_CHECK_NE(publish("second", {"--rounds", "2", "--start-generation", "5"}), 0);
  HGM_CHECK(hgmt::file_contains(dir.file("second"), "frame refused: "));
  HGM_CHECK(hgmt::file_contains(dir.file("second"), "topology generation"));
  // Without a given generation a later publisher is always newer.
  HGM_CHECK_EQ(publish("third", {"--rounds", "2"}), 0);
  // An epoch that is not installed ends the session.
  HGM_CHECK_NE(publish("forger", {"--rounds", "2", "--force-epoch", "4242"}), 0);
}

HGM_TEST(contract_tools, damaged_state_refuses_the_start) {
  hgmt::TempDir dir("tools-damaged");
  const std::filesystem::path state = dir.file("state");
  std::filesystem::create_directories(state);
  const std::string damaged = "this is not a snapshot of the governor, but it is longer than its header";
  {
    std::ofstream out(state / "state.bin", std::ios::binary);
    out << damaged;
  }
  hgmt::ChildProcess coordinator;
  HGM_CHECK(coordinator.spawn(HGM_COORDINATOR_EXE, {"--port", "0", "--state-dir", state.string()},
                              dir.file("log")));
  HGM_CHECK(!serves(coordinator, dir.file("log")));
  HGM_CHECK_EQ(coordinator.wait(), 1);
  HGM_CHECK_EQ(hgmt::read_text(state / "state.bin"), damaged);
}

HGM_TEST(contract_tools, a_taken_port_costs_no_epoch) {
  hgmt::TempDir dir("tools-port");
  Listener holder;
  HGM_CHECK(holder.bind_and_listen(Endpoint{"127.0.0.1", 0}).ok());
  const std::string state = dir.file("state").string();
  hgmt::ChildProcess refused;
  HGM_CHECK(refused.spawn(HGM_COORDINATOR_EXE,
                          {"--port", std::to_string(holder.port()), "--state-dir", state},
                          dir.file("refused")));
  HGM_CHECK_NE(refused.wait(), 0);
  hgmt::ChildProcess coordinator;
  HGM_CHECK(coordinator.spawn(HGM_COORDINATOR_EXE, {"--port", "0", "--state-dir", state},
                              dir.file("log")));
  HGM_CHECK(serves(coordinator, dir.file("log")));
  const std::string epoch = hgmt::extract_field(dir.file("log"), "READY", "epoch");
  HGM_CHECK(!epoch.empty());
  HGM_CHECK_EQ(std::stoull(epoch, nullptr, 16), 1ull);
}

HGM_TEST(contract_tools, a_failed_last_commit_is_a_failure) {
  hgmt::TempDir dir("tools-commit");
  const std::filesystem::path state = dir.file("state");
  const std::filesystem::path log = dir.file("log");
  hgmt::ChildProcess coordinator;
  HGM_CHECK(coordinator.spawn(HGM_COORDINATOR_EXE,
                              {"--port", "0", "--state-dir", state.string(), "--exit-after-evals", "1"},
                              log));
  HGM_CHECK(serves(coordinator, log));
  // A folder in place of the snapshot cannot be replaced by a file.
  HGM_CHECK(std::filesystem::remove(state / "state.bin"));
  std::filesystem::create_directories(state / "state.bin" / "taken");
  hgmt::ChildProcess publisher;
  HGM_CHECK(publisher.spawn(HGM_PUBLISHER_EXE,
                            publisher_args(hgmt::extract_field(log, "READY", "port"), "last",
                                           {"--rounds", "1"}),
                            dir.file("publisher")));
  HGM_CHECK(ends(coordinator));
  HGM_CHECK_NE(coordinator.wait(), 0);
  HGM_CHECK(hgmt::file_contains(log, "COMMIT "));
  HGM_CHECK(!hgmt::file_contains(log, "COMMIT ok"));
}

#endif

// --- synthetic fabric -------------------------------------------------------

HGM_TEST(contract_tools, a_population_beyond_the_bounds_is_reported) {
  SyntheticConfig paths;
  paths.region_count = 1;
  paths.resources_per_region = 4;
  paths.path_resource_density_ppm = 1000000;
  paths.path_fan_in = static_cast<std::uint32_t>(Limits::kMaxPaths / 2);
  HGM_CHECK(!SyntheticFabric(paths).build_ok());

  SyntheticConfig regions;
  regions.region_count = static_cast<std::uint32_t>(Limits::kMaxRegions) + 1;
  regions.resources_per_region = 1;
  const SyntheticFabric refused(regions);
  HGM_CHECK(!refused.build_ok());
  // Refused before anything was generated.
  HGM_CHECK_EQ(refused.topology().resource_count(), static_cast<std::size_t>(0));
}

HGM_TEST(contract_tools, the_generator_follows_its_seed_and_its_sizes) {
  SyntheticConfig config;
  config.evidence_density_ppm = 500000;
  config.resources_per_region = 64;
  const SyntheticFabric first(config);
  const SyntheticFabric same(config);
  config.seed = 7;
  const SyntheticFabric other(config);
  HGM_CHECK_EQ(first.signals().id(), same.signals().id());
  HGM_CHECK_NE(first.signals().id(), other.signals().id());

  // Large units saturate as asked instead of wrapping.
  SyntheticConfig large;
  large.capacity_units = UINT64_MAX / 2;
  large.queue_limit_units = UINT64_MAX / 2;
  const SyntheticFabric fabric(large);
  HGM_CHECK_EQ(fabric.saturated_resources().size(), static_cast<std::size_t>(1));
  const ResourceSignals* record = fabric.signals().find(fabric.saturated_resources().front());
  HGM_CHECK(record != nullptr && record->utilized_units > large.capacity_units / 10 * 9);
}

HGM_TEST(contract_tools, the_readme_example_confirms_a_hotspot) {
  Millis now = 10000;
  std::uint64_t generation = 1;
  const CoordinatorEpoch epoch = CoordinatorEpoch::from(1);
  const BootId boot = BootId::from(1);

  hgm::SyntheticFabric fabric;  // SYNTHETIC population
  hgm::Engine engine;
  hgm::Decision decision;
  for (int round = 0; round < 4; ++round) {
    now += 1000;
    ++generation;
    fabric.rebuild(now, generation);
    const hgm::PolicySnapshot policy = fabric.policy(now);
    hgm::DecisionInput input;
    input.topology = &fabric.topology();
    input.capacity = &fabric.capacity();
    input.signals = &fabric.signals();
    input.paths = &fabric.paths();
    input.traffic = &fabric.traffic();
    input.policy = &policy;  // a live PolicySnapshot
    input.now = now;
    input.epoch = epoch;
    input.boot = boot;
    input.tracker = &engine.tracker();
    decision = engine.decide(input);
    // Nothing is confirmed before the persistence window is met.
    if (round < 2) HGM_CHECK(decision.assessment.hotspots.empty());
  }
  HGM_CHECK_EQ(decision.assessment.scope, CongestionScope::Localized);
  HGM_CHECK_EQ(decision.assessment.hotspots.size(), static_cast<std::size_t>(1));
  HGM_CHECK(!decision.plan.intents.empty());
  HGM_CHECK(!decision.explanation.empty());
}
