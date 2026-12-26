// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "hgm/journal.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "file_io.hpp"
#include "hgm/byteio.hpp"
#include "hgm/digest.hpp"
#include "hgm/limits.hpp"
#include "hgm/version.hpp"

namespace hgm {
namespace {

std::uint32_t u32_at(std::span<const std::byte> bytes, std::size_t offset) noexcept {
  std::uint32_t value = 0;
  ByteReader reader(bytes.subspan(offset, sizeof(value)));
  static_cast<void>(reader.u32(value));
  return value;
}

// Length of the record that starts here according to its own intact header,
// or 0 when there is no intact header.
std::uint64_t declared_length(std::span<const std::byte> bytes) noexcept {
  if (bytes.size() < kJournalHeaderBytes || u32_at(bytes, 0) != kJournalMagic) return 0;
  std::uint64_t header_crc = 0;
  ByteReader reader(bytes.subspan(kJournalHeaderBytes - 8, 8));
  if (!reader.u64(header_crc) || header_crc != crc64(bytes.first(kJournalHeaderBytes - 8))) return 0;
  return kJournalHeaderBytes + static_cast<std::uint64_t>(u32_at(bytes, 12));
}

// Hands every intact record to visit, in file order, and sets end to the offset
// behind the last one. What follows it is a torn tail. An incomplete record in
// front of an intact one is what a failed append left behind; it was reported as
// failed and is passed over. A complete but damaged record there means that a
// durable record is lost, which is refused.
template <class Visit>
Status scan_records(std::span<const std::byte> bytes, std::size_t& end, Visit visit) {
  end = 0;
  std::size_t offset = 0;
  Sequence last_sequence = 0;
  JournalRecord record;
  while (offset < bytes.size()) {
    const std::span<const std::byte> rest = bytes.subspan(offset);
    std::size_t consumed = decode_journal_record(rest, record);
    if (consumed == 0) {
      if (rest.size() >= 8 && u32_at(rest, 0) == kJournalMagic && u32_at(rest, 4) > kDurableFormatVersion) {
        return Status::failure(ErrorCode::PersistenceVersionUnsupported,
                               "journal format version " + std::to_string(u32_at(rest, 4)) + " is not supported");
      }
      const std::uint64_t declared = declared_length(rest);
      std::size_t next = 1;
      while (next + kJournalHeaderBytes <= rest.size()) {
        if (u32_at(rest, next) == kJournalMagic) {
          consumed = decode_journal_record(rest.subspan(next), record);
          if (consumed != 0 && record.sequence > last_sequence) break;
          consumed = 0;
        }
        ++next;
      }
      if (consumed == 0) return Status::success();
      if (next >= kJournalHeaderBytes && declared <= next) {
        return Status::failure(ErrorCode::PersistenceCorrupt, "a record inside the journal is damaged");
      }
      offset += next;
    }
    if (record.sequence <= last_sequence) {
      return Status::failure(ErrorCode::PersistenceCorrupt, "journal sequence does not increase");
    }
    last_sequence = record.sequence;
    offset += consumed;
    end = offset;
    visit(record);
  }
  return Status::success();
}

}  // namespace

std::string_view to_string(JournalRecordType type) noexcept {
  switch (type) {
    case JournalRecordType::Unknown: return "unknown";
    case JournalRecordType::BootRecord: return "boot";
    case JournalRecordType::EpochAdvance: return "epoch-advance";
    case JournalRecordType::PolicyCommit: return "policy-commit";
    case JournalRecordType::HotspotCommit: return "hotspot-commit";
    case JournalRecordType::InterventionCommit: return "intervention-commit";
    case JournalRecordType::EvaluationCheckpoint: return "evaluation-checkpoint";
    case JournalRecordType::PublisherDeath: return "publisher-death";
  }
  return "unknown";
}

void encode_journal_record(const JournalRecord& record, std::vector<std::byte>& out) {
  out.clear();
  out.reserve(kJournalHeaderBytes + record.payload.size());
  ByteWriter writer(out);
  writer.u32(kJournalMagic);
  writer.u32(kDurableFormatVersion);
  writer.u32(static_cast<std::uint32_t>(record.type));
  writer.u32(static_cast<std::uint32_t>(record.payload.size()));
  writer.u64(record.sequence);
  writer.i64(record.at);
  writer.u64(crc64(std::span<const std::byte>(record.payload.data(), record.payload.size())));
  writer.u64(crc64(std::span<const std::byte>(out.data(), out.size())));
  writer.raw(std::span<const std::byte>(record.payload.data(), record.payload.size()));
}

std::size_t decode_journal_record(std::span<const std::byte> bytes, JournalRecord& out) {
  if (bytes.size() < kJournalHeaderBytes) return 0;
  ByteReader reader(bytes);
  std::uint32_t magic = 0;
  std::uint32_t version = 0;
  std::uint32_t type = 0;
  std::uint32_t payload_length = 0;
  if (!reader.u32(magic) || !reader.u32(version) || !reader.u32(type) || !reader.u32(payload_length)) {
    return 0;
  }
  if (magic != kJournalMagic) return 0;
  if (version != kDurableFormatVersion) return 0;
  if (static_cast<std::size_t>(payload_length) > Limits::kMaxJournalRecordBytes) return 0;

  const std::size_t total = kJournalHeaderBytes + static_cast<std::size_t>(payload_length);
  if (bytes.size() < total) return 0;

  const std::uint64_t expected_record_crc = crc64(bytes.first(kJournalHeaderBytes - 8));
  std::uint64_t sequence = 0;
  Millis at = kNoTime;
  std::uint64_t payload_crc = 0;
  std::uint64_t record_crc = 0;
  if (!reader.u64(sequence) || !reader.i64(at) || !reader.u64(payload_crc) ||
      !reader.u64(record_crc)) {
    return 0;
  }
  if (record_crc != expected_record_crc) return 0;
  const std::span<const std::byte> payload = bytes.subspan(kJournalHeaderBytes, payload_length);
  if (crc64(payload) != payload_crc) return 0;

  out.type = static_cast<JournalRecordType>(type);
  out.sequence = sequence;
  out.at = at;
  out.payload.assign(payload.begin(), payload.end());
  return total;
}

Journal::Journal(std::filesystem::path path, std::uint64_t max_bytes)
    : path_(std::move(path)), max_bytes_(max_bytes) {}

Status Journal::open() {
  if (open_) return Status::failure(ErrorCode::AlreadyStarted, "journal is already open");

  std::vector<std::byte> bytes;
  const Result<bool> present = file_exists(path_);
  if (!present.ok()) return present.status();
  if (present.value()) {
    Result<std::vector<std::byte>> read = read_file_all(path_, max_bytes_);
    if (!read.ok()) return read.status();
    bytes = std::move(read).value();
  } else {
    // Create the journal eagerly: a store that commits an empty record set must
    // still have a durable, synchronisable file.
    Status created =
        write_file_all(path_, std::span<const std::byte>());
    if (!created.ok()) return created;
    created = sync_directory(path_.parent_path());
    if (!created.ok()) return created;
  }

  std::size_t offset = 0;
  std::uint64_t records = 0;
  Sequence last_sequence = 0;
  const Status scanned = scan_records(std::span<const std::byte>(bytes.data(), bytes.size()), offset,
                                      [&records, &last_sequence](const JournalRecord& record) {
                                        ++records;
                                        last_sequence = record.sequence;
                                      });
  if (!scanned.ok()) return scanned;

  report_.valid_bytes = offset;
  report_.discarded_tail_bytes = static_cast<std::uint64_t>(bytes.size()) - offset;
  report_.records = records;
  report_.last_sequence = last_sequence;
  report_.truncated_tail = offset != bytes.size();

  if (report_.truncated_tail) {
    Status status = truncate_file(path_, report_.valid_bytes);
    if (!status.ok()) return status;
  }
  bytes_ = report_.valid_bytes;
  records_ = records;
  failed_append_ = false;
  last_sequence_ = last_sequence;
  open_ = true;
  return Status::success();
}

Status Journal::close() {
  if (!open_) return Status::success();
  open_ = false;
  return Status::success();
}

Status Journal::append(JournalRecordType type, std::span<const std::byte> payload, Millis at) {
  if (!open_) return Status::failure(ErrorCode::NotStarted, "journal is not open");
  if (payload.size() > Limits::kMaxJournalRecordBytes) {
    return Status::failure(ErrorCode::BoundExceeded, "journal record exceeds the bound");
  }
  if (records_ >= Limits::kMaxJournalRecords) {
    return Status::failure(ErrorCode::DurableGrowthExceeded, "journal holds its maximum number of records");
  }
  if (last_sequence_ == std::numeric_limits<Sequence>::max()) {
    return Status::failure(ErrorCode::BoundExceeded, "journal sequence is exhausted");
  }
  Status status = cut_failed_append();
  if (!status.ok()) return status;
  JournalRecord record;
  record.type = type;
  record.sequence = last_sequence_ + 1;
  record.at = at;
  record.payload.assign(payload.begin(), payload.end());

  std::vector<std::byte> encoded;
  encode_journal_record(record, encoded);
  if (bytes_ + encoded.size() > max_bytes_) {
    return Status::failure(ErrorCode::DurableGrowthExceeded, "journal would exceed its configured bound");
  }
  status = append_file_all(path_, std::span<const std::byte>(encoded.data(), encoded.size()));
  if (!status.ok()) {
    // Part of the record may be in the file; no later record may follow it.
    failed_append_ = true;
    static_cast<void>(cut_failed_append());
    return status;
  }
  bytes_ += encoded.size();
  ++records_;
  last_sequence_ = record.sequence;
  return Status::success();
}

Status Journal::sync() {
  if (!open_) return Status::failure(ErrorCode::NotStarted, "journal is not open");
  return fsync_file(path_);
}

Result<std::vector<JournalRecord>> Journal::replay(std::size_t max_records) const {
  std::vector<JournalRecord> records;
  const Result<bool> present = file_exists(path_);
  if (!present.ok()) return present.status();
  if (!present.value()) return records;
  Result<std::vector<std::byte>> read = read_file_all(path_, max_bytes_);
  if (!read.ok()) return read.status();
  const std::vector<std::byte> bytes = std::move(read).value();

  std::size_t end = 0;
  bool exceeded = false;
  const Status scanned = scan_records(std::span<const std::byte>(bytes.data(), bytes.size()), end,
                                      [&records, &exceeded, max_records](const JournalRecord& record) {
                                        exceeded = exceeded || records.size() >= max_records;
                                        if (!exceeded) records.push_back(record);
                                      });
  if (!scanned.ok()) return scanned;
  if (exceeded) {
    return Status::failure(ErrorCode::DurableGrowthExceeded, "journal holds more records than its bound");
  }
  return records;
}

Status Journal::reset() {
  if (!open_) return Status::failure(ErrorCode::NotStarted, "journal is not open");
  const Status status = write_file_all(path_, std::span<const std::byte>());
  if (!status.ok()) {
    // Opening the file may have emptied it already.
    const Result<std::uint64_t> size = hgm::file_size(path_);
    if (!size.ok() || size.value() != 0) return status;
  }
  bytes_ = 0;
  records_ = 0;
  failed_append_ = false;
  return status;
}

Status Journal::rewind(const Mark& to) {
  if (!open_) return Status::failure(ErrorCode::NotStarted, "journal is not open");
  if (to.bytes > bytes_) {
    return Status::failure(ErrorCode::InvalidArgument, "journal mark is newer than the journal");
  }
  if (to.bytes == bytes_) return cut_failed_append();
  const Status status = truncate_file(path_, to.bytes);
  if (!status.ok()) return status;
  bytes_ = to.bytes;
  records_ = to.records;
  last_sequence_ = to.last_sequence;
  failed_append_ = false;
  return fsync_file(path_);
}

void Journal::continue_after(Sequence sequence) noexcept {
  last_sequence_ = std::max(last_sequence_, sequence);
}

Status Journal::cut_failed_append() {
  if (!failed_append_) return Status::success();
  const Result<std::uint64_t> size = hgm::file_size(path_);
  if (!size.ok()) return size.status();
  if (size.value() > bytes_) {
    const Status status = truncate_file(path_, bytes_);
    if (!status.ok()) return status;
  }
  failed_append_ = false;
  return Status::success();
}

}  // namespace hgm
