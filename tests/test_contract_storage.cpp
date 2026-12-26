// Durability and evidence promises of the README, one case for each that was once broken.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#endif

#include "hgm/byteio.hpp"
#include "hgm/digest.hpp"
#include "hgm/journal.hpp"
#include "hgm/limits.hpp"
#include "hgm/signals.hpp"
#include "hgm/store.hpp"
#include "hgm/topology.hpp"
#include "hgm/traffic.hpp"
#include "hgm/version.hpp"
#include "tempdir.hpp"
#include "testing.hpp"

using namespace hgm;
using hgmt::TempDir;

namespace {

using Bytes = std::vector<std::byte>;

std::string content_of(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

void write_bytes(const std::filesystem::path& path, const Bytes& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void patch_file(const std::filesystem::path& path, std::uint64_t offset, char value) {
  std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
  file.seekp(static_cast<std::streamoff>(offset));
  file.write(&value, 1);
}

StoreConfig store_in(const TempDir& dir) {
  StoreConfig config;
  config.directory = dir.path;
  return config;
}

DurableState state_with(std::uint64_t epoch, std::uint64_t boot = 1) {
  DurableState state;
  state.format_version = kDurableFormatVersion;
  state.written_by_boot = BootId::from(boot);
  state.epoch = CoordinatorEpoch::from(epoch);
  state.written_at = 1000;
  return state;
}

Bytes epoch_payload(std::uint64_t epoch, std::uint64_t boot) {
  Bytes payload;
  ByteWriter writer(payload);
  writer.u64(epoch);
  writer.u64(boot);
  writer.i64(1000);
  return payload;
}

JournalRecord epoch_record(std::uint64_t epoch, std::uint64_t boot = 1, Sequence sequence = 0) {
  return JournalRecord{JournalRecordType::EpochAdvance, sequence, 1000, epoch_payload(epoch, boot)};
}

void add_record(Bytes& file, const JournalRecord& record) {
  Bytes encoded;
  encode_journal_record(record, encoded);
  file.insert(file.end(), encoded.begin(), encoded.end());
}

std::uint64_t durable_epoch(const StoreConfig& config) {
  Store store(config);
  if (!store.open().ok()) return 0;
  const Result<RecoveredState> recovered = store.recover();
  return recovered.ok() ? recovered.value().last_epoch.value() : 0;
}

}  // namespace

// --- what a restart applies ---------------------------------------------------

HGM_TEST(contract_storage, an_epoch_in_the_journal_counts_without_a_snapshot) {
  TempDir dir("first-commit");
  // The first commit ever died between the journal and the snapshot.
  Bytes file;
  add_record(file, epoch_record(7, 5, 1));
  write_bytes(dir.file("journal.log"), file);

  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  const Result<RecoveredState> recovered = store.recover();
  HGM_CHECK(recovered.ok());
  HGM_CHECK(recovered.value().recovered);
  HGM_CHECK_EQ(recovered.value().last_epoch, CoordinatorEpoch::from(7));
  HGM_CHECK_EQ(recovered.value().previous_boot, BootId::from(5));
  HGM_CHECK_EQ(recovered.value().applied_journal_records, 1ull);
}

HGM_TEST(contract_storage, an_epoch_advanced_after_a_restart_survives_a_crash) {
  TempDir dir("restart-numbering");
  {
    Store store(store_in(dir));
    HGM_CHECK(store.open().ok());
    DurableState state = state_with(3);
    state.journal_sequence = 50;
    HGM_CHECK(store.commit(state, {}).ok());
  }
  // The next process advanced the epoch and died before its snapshot. Version
  // 1.0.0 numbered the records of a new process from 1 again.
  Bytes file;
  add_record(file, epoch_record(4, 8, 1));
  write_bytes(dir.file("journal.log"), file);

  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  const Result<RecoveredState> recovered = store.recover();
  HGM_CHECK(recovered.ok());
  HGM_CHECK_EQ(recovered.value().last_epoch, CoordinatorEpoch::from(4));
  HGM_CHECK_EQ(recovered.value().previous_boot, BootId::from(8));
}

HGM_TEST(contract_storage, a_restart_continues_the_journal_numbering) {
  TempDir dir("continued-numbering");
  Sequence last = 0;
  {
    Store store(store_in(dir));
    HGM_CHECK(store.open().ok());
    for (std::uint64_t epoch = 1; epoch <= 3; ++epoch) {
      HGM_CHECK(store.commit(state_with(epoch), {epoch_record(epoch)}).ok());
    }
    last = store.journal_sequence();
  }
  HGM_CHECK_EQ(last, 3ull);
  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  HGM_CHECK_EQ(store.journal_sequence(), last);
}

HGM_TEST(contract_storage, records_inside_the_snapshot_are_not_applied_again) {
  TempDir dir("covered-records");
  {
    Store store(store_in(dir));
    HGM_CHECK(store.open().ok());
    HGM_CHECK(store.commit(state_with(2), {epoch_record(2)}).ok());
  }
  // The crash came after the snapshot was replaced and before the journal was reset.
  Bytes file;
  add_record(file, epoch_record(2, 1, 1));
  write_bytes(dir.file("journal.log"), file);

  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  const Result<RecoveredState> recovered = store.recover();
  HGM_CHECK(recovered.ok());
  HGM_CHECK_EQ(recovered.value().last_epoch, CoordinatorEpoch::from(2));
  HGM_CHECK_EQ(recovered.value().applied_journal_records, 0ull);
}

HGM_TEST(contract_storage, a_failed_commit_is_not_applied_by_a_restart) {
  TempDir dir("failed-snapshot");
  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  HGM_CHECK(store.commit(state_with(3), {epoch_record(3)}).ok());
  // A folder in the place of the temporary snapshot makes the snapshot fail.
  std::filesystem::create_directories(dir.file("state.bin.tmp") / "inside");
  HGM_CHECK(!store.commit(state_with(9), {epoch_record(9)}).ok());
  std::filesystem::remove_all(dir.file("state.bin.tmp"));
  HGM_CHECK(store.close().ok());

  HGM_CHECK_EQ(durable_epoch(store_in(dir)), 3ull);
}

HGM_TEST(contract_storage, a_refused_record_withdraws_the_records_before_it) {
  TempDir dir("half-a-commit");
  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  HGM_CHECK(store.commit(state_with(3), {epoch_record(3)}).ok());
  JournalRecord oversized;
  oversized.type = JournalRecordType::HotspotCommit;
  oversized.payload.resize(Limits::kMaxJournalRecordBytes + 1);
  HGM_CHECK_EQ(store.commit(state_with(9), {epoch_record(9), oversized}).code(), ErrorCode::BoundExceeded);
  HGM_CHECK_EQ(store.journal_bytes(), 0ull);
  HGM_CHECK(store.close().ok());
  HGM_CHECK_EQ(durable_epoch(store_in(dir)), 3ull);

  // The store goes on afterwards.
  HGM_CHECK(store.open().ok());
  HGM_CHECK(store.commit(state_with(4), {epoch_record(4)}).ok());
  HGM_CHECK(store.close().ok());
  HGM_CHECK_EQ(durable_epoch(store_in(dir)), 4ull);
}

HGM_TEST(contract_storage, a_durable_epoch_is_never_lowered) {
  TempDir dir("highest-epoch");
  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  HGM_CHECK(store.commit(state_with(3), {epoch_record(9)}).ok());
  HGM_CHECK_EQ(store.recover().value().last_epoch, CoordinatorEpoch::from(9));
  HGM_CHECK(store.commit(state_with(3), {}).ok());
  HGM_CHECK_EQ(store.recover().value().last_epoch, CoordinatorEpoch::from(9));
}

HGM_TEST(contract_storage, an_epoch_without_a_successor_is_refused) {
  TempDir dir("last-epoch");
  const std::uint64_t last = std::numeric_limits<std::uint64_t>::max();
  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  // A restart always advances the epoch, and nothing follows this one.
  HGM_CHECK_EQ(store.commit(state_with(last), {epoch_record(last)}).code(), ErrorCode::BoundExceeded);
  HGM_CHECK(store.commit(state_with(last - 1), {epoch_record(last - 1)}).ok());
}

// --- bounds -------------------------------------------------------------------

HGM_TEST(contract_storage, a_commit_above_the_record_bound_is_refused) {
  TempDir dir("record-bound");
  StoreConfig config = store_in(dir);
  config.max_journal_records = 2;
  Store store(config);
  HGM_CHECK(store.open().ok());
  HGM_CHECK_EQ(store.commit(state_with(3), {epoch_record(1), epoch_record(2), epoch_record(3)}).code(),
               ErrorCode::DurableGrowthExceeded);
  HGM_CHECK(store.commit(state_with(2), {epoch_record(1), epoch_record(2)}).ok());
}

HGM_TEST(contract_storage, records_above_the_bound_are_not_left_out_silently) {
  TempDir dir("record-bound-read");
  Bytes file;
  for (std::uint64_t i = 1; i <= 3; ++i) add_record(file, epoch_record(i + 2, 1, i));
  write_bytes(dir.file("journal.log"), file);
  StoreConfig config = store_in(dir);
  config.max_journal_records = 2;
  Store store(config);
  Status status = store.open();
  if (status.ok()) status = store.recover().status();
  HGM_CHECK_EQ(status.code(), ErrorCode::DurableGrowthExceeded);
  HGM_CHECK_EQ(content_of(dir.file("journal.log")).size(), file.size());

  // At the bound everything is applied, and what an interrupted commit left
  // behind does not block the next one.
  config.max_journal_records = 3;
  Store enough(config);
  HGM_CHECK(enough.open().ok());
  HGM_CHECK_EQ(enough.recover().value().last_epoch, CoordinatorEpoch::from(5));
  HGM_CHECK(enough.commit(state_with(6), {epoch_record(6)}).ok());
  HGM_CHECK_EQ(enough.recover().value().last_epoch, CoordinatorEpoch::from(6));
}

HGM_TEST(contract_storage, a_snapshot_accepted_at_the_byte_bound_loads_again) {
  TempDir dir("byte-bound");
  const DurableState state = state_with(5);
  Bytes body;
  encode_durable_state(state, body);
  StoreConfig config = store_in(dir);
  config.max_bytes = body.size() + 8;
  bool accepted = false;
  {
    Store store(config);
    HGM_CHECK(store.open().ok());
    accepted = store.commit(state, {}).ok();
  }
  HGM_CHECK_EQ(durable_epoch(config), accepted ? 5ull : 0ull);

  // A snapshot of version 1.0.0, which did not count the header.
  {
    Store store(store_in(dir));
    HGM_CHECK(store.open().ok());
    HGM_CHECK(store.commit(state, {}).ok());
  }
  HGM_CHECK_EQ(durable_epoch(config), 5ull);
}

// --- damaged, foreign and unreadable files ------------------------------------

HGM_TEST(contract_storage, a_damaged_or_newer_snapshot_is_not_replaced) {
  for (const bool newer : {false, true}) {
    TempDir dir("kept-snapshot");
    {
      Store store(store_in(dir));
      HGM_CHECK(store.open().ok());
      HGM_CHECK(store.commit(state_with(12), {}).ok());
    }
    patch_file(dir.file("state.bin"), newer ? 4u : 45u, 'X');
    const std::string before = content_of(dir.file("state.bin"));

    Store store(store_in(dir));
    HGM_CHECK(store.open().ok());
    const Result<RecoveredState> recovered = store.recover();
    HGM_CHECK(recovered.ok());
    HGM_CHECK(!recovered.value().recovered);
    const Status committed = store.commit(state_with(1), {epoch_record(1)});
    HGM_CHECK_EQ(committed.code(), newer ? ErrorCode::PersistenceVersionUnsupported : ErrorCode::PersistenceCorrupt);
    HGM_CHECK(content_of(dir.file("state.bin")) == before);
  }
}

HGM_TEST(contract_storage, damage_inside_the_journal_is_refused_and_left_alone) {
  TempDir dir("damaged-journal");
  Bytes file;
  for (std::uint64_t i = 1; i <= 3; ++i) add_record(file, epoch_record(i, 1, i));
  const std::size_t second = file.size() / 3;
  for (const std::size_t offset : {second + 2, second + 20, second + kJournalHeaderBytes + 1}) {
    Bytes damaged = file;
    damaged[offset] ^= std::byte{0x40};
    write_bytes(dir.file("journal.log"), damaged);
    Journal journal(dir.file("journal.log"));
    HGM_CHECK_EQ(journal.open().code(), ErrorCode::PersistenceCorrupt);
    HGM_CHECK(!journal.is_open());
    HGM_CHECK_EQ(content_of(dir.file("journal.log")).size(), damaged.size());
  }
}

HGM_TEST(contract_storage, a_newer_journal_is_refused_and_left_alone) {
  TempDir dir("newer-journal");
  Bytes file;
  add_record(file, epoch_record(6, 1, 1));
  // The same record as a later format version would write it, with a valid header checksum.
  file[4] = static_cast<std::byte>(kDurableFormatVersion + 1);
  Bytes crc;
  ByteWriter writer(crc);
  writer.u64(crc64(std::span<const std::byte>(file.data(), kJournalHeaderBytes - 8)));
  for (std::size_t i = 0; i < crc.size(); ++i) file[kJournalHeaderBytes - 8 + i] = crc[i];
  write_bytes(dir.file("journal.log"), file);

  Store store(store_in(dir));
  HGM_CHECK_EQ(store.open().code(), ErrorCode::PersistenceVersionUnsupported);
  HGM_CHECK_EQ(content_of(dir.file("journal.log")).size(), file.size());
}

HGM_TEST(contract_storage, a_repeated_journal_sequence_is_refused) {
  TempDir dir("repeated-sequence");
  Bytes file;
  add_record(file, epoch_record(1, 1, 1));
  add_record(file, epoch_record(2, 1, 2));
  add_record(file, epoch_record(3, 1, 2));
  write_bytes(dir.file("journal.log"), file);
  Journal journal(dir.file("journal.log"));
  HGM_CHECK_EQ(journal.open().code(), ErrorCode::PersistenceCorrupt);
}

HGM_TEST(contract_storage, remains_of_a_failed_append_do_not_hide_later_records) {
  TempDir dir("append-remains");
  // Version 1.0.0 left the first part of a failed append in place and wrote the
  // next record behind it.
  Bytes failed;
  add_record(failed, epoch_record(5, 1, 2));
  for (const std::size_t kept : {std::size_t{10}, kJournalHeaderBytes, failed.size() - 1}) {
    Bytes file;
    add_record(file, epoch_record(4, 1, 1));
    file.insert(file.end(), failed.begin(), failed.begin() + static_cast<std::ptrdiff_t>(kept));
    add_record(file, epoch_record(6, 1, 2));
    write_bytes(dir.file("journal.log"), file);
    HGM_CHECK_EQ(durable_epoch(store_in(dir)), 6ull);
  }
}

HGM_TEST(contract_storage, undefined_classes_are_refused) {
  TempDir dir("undefined-classes");
  DurableState state = state_with(2);
  DurableHotspot hotspot;
  hotspot.id = HotspotId::from(1);
  hotspot.key = "k";
  hotspot.scope = CongestionScope::Localized;
  state.hotspots.push_back(hotspot);
  Bytes bytes;
  encode_durable_state(state, bytes);
  DurableState decoded;
  HGM_CHECK(decode_durable_state(std::span<const std::byte>(bytes.data(), bytes.size()), decoded).ok());
  // 48 bytes of header and count, then id, key length and the key of one byte.
  HGM_CHECK_EQ(bytes[48 + 13], static_cast<std::byte>(CongestionScope::Localized));
  bytes[48 + 13] = std::byte{200};
  HGM_CHECK_EQ(decode_durable_state(std::span<const std::byte>(bytes.data(), bytes.size()), decoded).code(),
               ErrorCode::PersistenceCorrupt);

  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  state.hotspots.front().severity = static_cast<Severity>(9);
  HGM_CHECK_EQ(store.commit(state, {}).code(), ErrorCode::InvalidArgument);
}

#if defined(_WIN32)

HGM_TEST(contract_storage, a_snapshot_that_cannot_be_examined_is_not_a_fresh_start) {
  TempDir dir("unexaminable");
  {
    Store store(store_in(dir));
    HGM_CHECK(store.open().ok());
    HGM_CHECK(store.commit(state_with(12), {}).ok());
  }
  // A file that is about to be deleted exists, but nobody can look at it.
  const HANDLE handle = ::CreateFileW(dir.file("state.bin").c_str(), DELETE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  HGM_CHECK(handle != INVALID_HANDLE_VALUE);
  FILE_DISPOSITION_INFO info{};
  info.DeleteFile = TRUE;
  const bool marked = ::SetFileInformationByHandle(handle, FileDispositionInfo, &info, sizeof(info)) != 0;
  Status status = Status::success();
  {
    Store store(store_in(dir));
    status = store.open();
    if (status.ok()) {
      const Result<RecoveredState> recovered = store.recover();
      status = recovered.ok() ? Status::success() : recovered.status();
    }
  }
  ::CloseHandle(handle);
  HGM_CHECK(marked);
  HGM_CHECK_EQ(status.code(), ErrorCode::PersistenceIoError);
}

HGM_TEST(contract_storage, a_snapshot_that_cannot_be_read_fails_the_recovery) {
  TempDir dir("unreadable");
  {
    Store store(store_in(dir));
    HGM_CHECK(store.open().ok());
    HGM_CHECK(store.commit(state_with(12), {}).ok());
  }
  const HANDLE handle = ::CreateFileW(dir.file("state.bin").c_str(), GENERIC_READ | GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
  HGM_CHECK(handle != INVALID_HANDLE_VALUE);
  OVERLAPPED range{};
  const bool locked = ::LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK, 0, 1u << 20, 0, &range) != 0;
  bool opened = false;
  ErrorCode code = ErrorCode::Ok;
  bool replaced = true;
  {
    Store store(store_in(dir));
    opened = store.open().ok();
    code = store.recover().status().code();
    replaced = store.commit(state_with(1), {}).ok();
  }
  ::CloseHandle(handle);
  HGM_CHECK(locked);
  HGM_CHECK(opened);
  HGM_CHECK_EQ(code, ErrorCode::PersistenceIoError);
  HGM_CHECK(!replaced);
  HGM_CHECK_EQ(durable_epoch(store_in(dir)), 12ull);
}

HGM_TEST(contract_storage, a_failed_append_leaves_nothing_in_front_of_later_records) {
  TempDir dir("partial-append");
  const std::filesystem::path path = dir.file("journal.log");
  Journal journal(path);
  HGM_CHECK(journal.open().ok());
  HGM_CHECK(journal.append(JournalRecordType::EpochAdvance, epoch_payload(1, 1), 1).ok());

  // The first 8192 bytes of the next record reach the file, the rest does not.
  const HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  HGM_CHECK(handle != INVALID_HANDLE_VALUE);
  OVERLAPPED range{};
  range.Offset = static_cast<DWORD>(journal.bytes() + 8192);
  const bool locked = ::LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK, 0, 1u << 16, 0, &range) != 0;
  const Bytes large(10000, std::byte{1});
  const Status failed = journal.append(JournalRecordType::HotspotCommit, large, 2);
  ::CloseHandle(handle);
  HGM_CHECK(locked);
  HGM_CHECK(!failed.ok());

  HGM_CHECK(journal.append(JournalRecordType::EpochAdvance, epoch_payload(2, 1), 3).ok());
  HGM_CHECK(journal.sync().ok());
  HGM_CHECK_EQ(content_of(path).size(), static_cast<std::size_t>(journal.bytes()));
  HGM_CHECK(journal.close().ok());

  Journal reopened(path);
  HGM_CHECK(reopened.open().ok());
  HGM_CHECK(!reopened.report().truncated_tail);
  HGM_CHECK_EQ(reopened.replay(8).value().size(), static_cast<std::size_t>(2));
}

HGM_TEST(contract_storage, a_commit_waits_for_a_copy_of_the_journal_to_finish) {
  TempDir dir("journal-reader");
  Store store(store_in(dir));
  HGM_CHECK(store.open().ok());
  // A backup program reads the journal and keeps writers out meanwhile.
  const HANDLE handle = ::CreateFileW(dir.file("journal.log").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  HGM_CHECK(handle != INVALID_HANDLE_VALUE);
  std::atomic<bool> started{false};
  std::thread backup([&started, handle] {
    while (!started.load()) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    ::CloseHandle(handle);
  });
  started.store(true);
  const Status committed = store.commit(state_with(2), {epoch_record(2)});
  backup.join();
  HGM_CHECK(committed.ok());
}

#endif

// --- evidence -----------------------------------------------------------------

namespace {

TopologySnapshot two_resources() {
  TopologySnapshot topology;
  topology.add_region(RegionId::from(1), "r");
  topology.add_resource(ResourceId::from(1), RegionId::from(1), ResourceKind::Switch, "a");
  topology.add_resource(ResourceId::from(2), RegionId::from(1), ResourceKind::Port, "b");
  topology.add_resource(ResourceId::from(3), RegionId::from(1), ResourceKind::Port, "c");
  return topology;
}

}  // namespace

HGM_TEST(contract_storage, links_need_an_identity_of_their_own) {
  TopologySnapshot absent = two_resources();
  absent.add_link(LinkId{}, ResourceId::from(1), ResourceId::from(2));
  HGM_CHECK_EQ(absent.build().code(), ErrorCode::InvalidArgument);

  TopologySnapshot repeated = two_resources();
  repeated.add_link(LinkId::from(4), ResourceId::from(1), ResourceId::from(2));
  repeated.add_link(LinkId::from(4), ResourceId::from(1), ResourceId::from(3));
  HGM_CHECK_EQ(repeated.build().code(), ErrorCode::InvalidArgument);
}

HGM_TEST(contract_storage, an_undirected_link_has_one_identity) {
  TopologySnapshot forward = two_resources();
  forward.add_link(LinkId::from(4), ResourceId::from(1), ResourceId::from(2));
  TopologySnapshot backward = two_resources();
  backward.add_link(LinkId::from(4), ResourceId::from(2), ResourceId::from(1));
  HGM_CHECK(forward.build().ok());
  HGM_CHECK(backward.build().ok());
  HGM_CHECK_EQ(forward.id(), backward.id());
}

HGM_TEST(contract_storage, undefined_kinds_and_qualities_are_refused) {
  TopologySnapshot topology = two_resources();
  topology.add_resource(ResourceId::from(9), RegionId::from(1), static_cast<ResourceKind>(77), "x");
  HGM_CHECK_EQ(topology.build().code(), ErrorCode::InvalidArgument);

  SignalSnapshot signals;
  signals.add(ResourceId::from(1)).quality = static_cast<TelemetryQuality>(5);
  HGM_CHECK_EQ(signals.build().code(), ErrorCode::InvalidArgument);

  TrafficSnapshot traffic;
  traffic.add(FlowId::from(1), PathId::from(1)).quality = static_cast<TelemetryQuality>(200);
  HGM_CHECK_EQ(traffic.build().code(), ErrorCode::InvalidArgument);
}

HGM_TEST(contract_storage, region_nesting_is_bounded) {
  const auto nested = [](std::uint64_t depth) {
    TopologySnapshot topology;
    for (std::uint64_t i = 1; i <= depth; ++i) topology.add_region(RegionId::from(i), "r", RegionId::from(i - 1));
    topology.add_resource(ResourceId::from(1), RegionId::from(depth), ResourceKind::Port, "a");
    topology.add_resource(ResourceId::from(2), RegionId::from(depth), ResourceKind::Port, "b");
    topology.add_resource(ResourceId::from(3), RegionId::from(1), ResourceKind::Port, "c");
    return topology;
  };
  TopologySnapshot modest = nested(100);
  HGM_CHECK(modest.build().ok());
  for (const std::uint64_t resource : {1ull, 2ull}) {
    const auto chain = modest.region_chain(ResourceId::from(resource));
    HGM_CHECK_EQ(chain.size(), static_cast<std::size_t>(100));
    HGM_CHECK_EQ(chain.front(), RegionId::from(100));
    HGM_CHECK_EQ(chain.back(), RegionId::from(1));
  }
  HGM_CHECK_EQ(modest.region_chain(ResourceId::from(3)).size(), static_cast<std::size_t>(1));

  // A few hundred kilobytes of evidence must not ask for memory that grows with
  // the square of the nesting depth.
  TopologySnapshot absurd = nested(8192);
  HGM_CHECK_EQ(absurd.build().code(), ErrorCode::BoundExceeded);
}

HGM_TEST(contract_storage, a_topology_is_not_fresh_before_it_becomes_valid) {
  TopologySnapshot topology = two_resources();
  HGM_CHECK(topology.build().ok());
  HGM_CHECK(topology.fresh_at(1000));
  topology.set_validity(2000, 3000);
  HGM_CHECK(!topology.fresh_at(1999));
  HGM_CHECK(topology.fresh_at(2000));
  HGM_CHECK(topology.fresh_at(3000));
  HGM_CHECK(!topology.fresh_at(3001));
}
