// Contract suite: what the store accepted can be read again, and what it could
// not store leaves no trace.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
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

#include "framework.hpp"
#include "pff/fabric.hpp"
#include "pff/store.hpp"
#include "support.hpp"
#include "tmpdir.hpp"

using namespace pff;
using pfftest::TempDir;

namespace {

StoreOptions writer(const TempDir& dir) {
  StoreOptions options;
  options.directory = dir.path();
  return options;
}

StoreOptions inspector(const TempDir& dir) {
  StoreOptions options;
  options.directory = dir.path();
  options.inspection_only = true;
  options.create_directory = false;
  return options;
}

std::vector<std::byte> policy_payload(std::uint64_t generation) {
  return encode_policy_record(pfftest::make_policy(generation));
}

// The generation a fresh store finds in the directory; 0 when there is none, and
// UINT64_MAX when the directory cannot be loaded.
std::uint64_t stored_policy(const TempDir& dir) {
  auto store = Store::open(writer(dir));
  if (!store.ok()) {
    return UINT64_MAX;
  }
  auto state = store.value()->load();
  if (!state.ok()) {
    return UINT64_MAX;
  }
  return state.value().has_policy ? state.value().policy.generation.value() : 0;
}

bool store_policy(const TempDir& dir, std::uint64_t generation) {
  auto store = Store::open(writer(dir));
  return store.ok() && store.value()->load().ok() &&
         store.value()->append(RecordType::policy_set, policy_payload(generation)).ok();
}

AttemptRecord attempt_record(std::uint64_t id, AttemptState state) {
  AttemptRecord attempt;
  attempt.id = AttemptId::from_value(id);
  attempt.epoch = Epoch::from_value(1);
  attempt.boot = BootId::from_value(7);
  attempt.incumbent = PathId::from_value(1);
  attempt.selected = PathId::from_value(100);
  attempt.set = AlternateSetId::from_value(3);
  attempt.set_generation = Generation::from_value(1);
  attempt.basis = pfftest::make_authority(1, 1, 1, 1, 1, 7);
  attempt.state = state;
  return attempt;
}

FenceRecord fence_record(std::uint64_t id, Reason reason) {
  FenceRecord fence;
  fence.id = FenceId::from_value(id);
  fence.epoch = Epoch::from_value(1);
  fence.boot = BootId::from_value(7);
  fence.path = PathId::from_value(100);
  fence.reason = reason;
  return fence;
}

void set_writable(const std::filesystem::path& path, bool writable) {
  std::error_code ec;
  // Windows knows one attribute for all: it follows the three bits together.
  std::filesystem::permissions(path,
                               std::filesystem::perms::owner_write |
                                   std::filesystem::perms::group_write |
                                   std::filesystem::perms::others_write,
                               writable ? std::filesystem::perm_options::add
                                        : std::filesystem::perm_options::remove,
                               ec);
}

#if defined(_WIN32)
// Leaves the directory with a snapshot of one policy and an empty journal.
bool store_snapshot(const TempDir& dir, std::uint64_t generation) {
  auto store = Store::open(writer(dir));
  if (!store.ok() ||
      !store.value()->append(RecordType::policy_set, policy_payload(generation)).ok()) {
    return false;
  }
  auto state = store.value()->load();
  return state.ok() && store.value()->write_snapshot(state.value()).ok();
}

AlternateSet large_set(std::uint64_t id) {
  AlternateSet set;
  set.id = AlternateSetId::from_value(id);
  set.generation = Generation::from_value(1);
  set.completeness = SetCompleteness::complete;
  const AuthorityVector authority = pfftest::make_authority(1, 1, 1, 1, 1, 1);
  for (std::uint64_t index = 0; index < 400; ++index) {
    set.candidates.push_back(pfftest::make_candidate(PathId::from_value(10 + index), 0, authority));
  }
  return set;
}

// Another program that holds a file open.
class Holder {
 public:
  Holder(const std::filesystem::path& path, DWORD access, DWORD share)
      : handle_(::CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr)) {}
  ~Holder() { close(); }
  Holder(const Holder&) = delete;
  Holder& operator=(const Holder&) = delete;

  [[nodiscard]] bool open() const { return handle_ != INVALID_HANDLE_VALUE; }
  [[nodiscard]] HANDLE handle() const { return handle_; }
  void close() {
    if (open()) {
      ::CloseHandle(handle_);
      handle_ = INVALID_HANDLE_VALUE;
    }
  }

 private:
  HANDLE handle_;
};
#endif

}  // namespace

// ---- identities ------------------------------------------------------------

PFF_TEST(store, replayed_records_keep_their_identities_used) {
  TempDir dir("identities");
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    PFF_CHECK(store.value()
                  ->append(RecordType::attempt_begin,
                           encode_attempt_record(attempt_record(7, AttemptState::claimed)))
                  .ok());
    PFF_CHECK(store.value()
                  ->append(RecordType::attempt_state,
                           encode_attempt_record(attempt_record(7, AttemptState::committed)))
                  .ok());
    PFF_CHECK(store.value()
                  ->append(RecordType::fence_recorded,
                           encode_fence_record(fence_record(5, Reason::path_fenced)))
                  .ok());
    LineageEntry entry;
    entry.decision = DecisionId::from_value(9);
    entry.attempt = AttemptId::from_value(7);
    entry.outcome = PromotionOutcome::promoted;
    PFF_CHECK(store.value()->append(RecordType::lineage_entry, encode_lineage_record(entry)).ok());
  }
  auto store = Store::open(writer(dir));
  PFF_REQUIRE(store.ok());
  auto state = store.value()->load();
  PFF_REQUIRE(state.ok());
  PFF_CHECK_EQ(state.value().attempt_sequence, std::uint64_t{7});
  PFF_CHECK_EQ(state.value().fence_sequence, std::uint64_t{5});
  PFF_CHECK_EQ(state.value().decision_sequence, std::uint64_t{9});
}

PFF_TEST(store, a_committed_attempt_survives_the_promotions_after_a_restart) {
  TempDir dir("restart-identity");
  FabricOptions options;
  options.directory = dir.path();
  AttemptId committed;
  const auto promote = [](Fabric& fabric, std::uint64_t round) -> AttemptId {
    const AuthorityVector now = fabric.authority();
    AlternateSet set;
    set.id = AlternateSetId::from_value(3);
    set.generation = Generation::from_value(round);
    set.completeness = SetCompleteness::complete;
    set.candidates.push_back(pfftest::make_candidate(PathId::from_value(100), 0, now));
    if (!fabric.apply_alternate_set(set).ok()) {
      return AttemptId::absent();
    }
    auto authorization = fabric.begin_promotion(PathId::from_value(1), IncumbentCondition::failed,
                                                set.id);
    if (!authorization.ok() || !authorization.value().authorized()) {
      return AttemptId::absent();
    }
    EffectEvidence effect;
    effect.id = EvidenceId::from_value(round);
    effect.path = PathId::from_value(100);
    effect.observation_seq = 50 + round;
    effect.effect_verified = true;
    effect.observed_under = now;
    const AttemptId id = authorization.value().grant.attempt;
    return fabric.record_effect(id, effect).ok() ? id : AttemptId::absent();
  };
  {
    auto fabric = Fabric::open(options);
    PFF_REQUIRE(fabric.ok());
    AuthorityVector authority;
    authority.topology = Generation::from_value(1);
    authority.path_authority = Generation::from_value(1);
    PFF_CHECK(fabric.value()->set_authority(authority).ok());
    PFF_CHECK(fabric.value()->apply_policy(pfftest::make_policy(1)).ok());
    PFF_CHECK(fabric.value()->apply_obligations(pfftest::make_obligations(1)).ok());
    committed = promote(*fabric.value(), 1);
    PFF_CHECK(committed.valid());
  }
  auto fabric = Fabric::open(options);
  PFF_REQUIRE(fabric.ok());
  const AttemptId second = promote(*fabric.value(), 2);
  PFF_CHECK(second.valid());
  PFF_CHECK(second != committed);
  // The record of the first promotion is still the record of the first promotion.
  auto first = fabric.value()->attempt(committed);
  PFF_REQUIRE(first.ok());
  PFF_CHECK_EQ(first.value().epoch.value(), std::uint64_t{1});
}

// ---- records that could not be read again ----------------------------------

PFF_TEST(store, a_record_the_recovery_would_refuse_is_not_accepted) {
  TempDir dir("unreadable-record");
  PFF_REQUIRE(store_policy(dir, 1));
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    PFF_REQUIRE(store.value()->load().ok());
    // No bytes at all, a reason and a record type outside their vocabularies.
    PFF_CHECK(!store.value()->append(RecordType::policy_set, {}).ok());
    PFF_CHECK(!store.value()
                   ->append(RecordType::fence_recorded,
                            encode_fence_record(fence_record(1, static_cast<Reason>(999))))
                   .ok());
    PFF_CHECK(!store.value()->append(static_cast<RecordType>(99), policy_payload(2)).ok());
    PFF_CHECK_EQ(store.value()->last_sequence(), std::uint64_t{1});
    PFF_CHECK(store.value()->append(RecordType::policy_set, policy_payload(3)).ok());
  }
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{3});
}

PFF_TEST(store, a_snapshot_the_recovery_would_refuse_does_not_replace_the_journal) {
  TempDir dir("unreadable-snapshot");
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    PFF_REQUIRE(store.value()->append(RecordType::policy_set, policy_payload(1)).ok());
    auto state = store.value()->load();
    PFF_REQUIRE(state.ok());
    DurableState crowded = state.value();
    for (std::uint64_t id = 1; id <= limits::max_fences + 1; ++id) {
      crowded.fences.push_back(fence_record(id, Reason::path_fenced));
    }
    PFF_CHECK(!store.value()->write_snapshot(crowded).ok());
  }
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{1});
}

PFF_TEST(store, a_malformed_counters_record_leaves_the_state_untouched) {
  DurableState counters;
  counters.attempt_sequence = 40;
  counters.fence_sequence = 41;
  counters.decision_sequence = 42;
  counters.attempts_dropped = 43;
  const std::vector<std::byte> payload = encode_counters_record(counters);
  for (std::size_t length = 0; length < payload.size(); ++length) {
    DurableState state;
    state.attempt_sequence = 3;
    state.fence_overflow = 4;
    state.attempts_dropped = 5;
    PFF_CHECK(!apply_record(state, RecordType::counters,
                            std::span<const std::byte>(payload.data(), length))
                   .ok());
    PFF_CHECK_EQ(state.attempt_sequence, std::uint64_t{3});
    PFF_CHECK_EQ(state.fence_sequence, std::uint64_t{0});
    PFF_CHECK_EQ(state.fence_overflow, std::uint64_t{4});
    PFF_CHECK_EQ(state.attempts_dropped, std::uint64_t{5});
  }
}

// ---- a store that was not loaded -------------------------------------------

PFF_TEST(store, an_append_before_the_load_follows_the_stored_records) {
  TempDir dir("append-first");
  PFF_REQUIRE(store_policy(dir, 1));
  PFF_REQUIRE(store_policy(dir, 2));
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    PFF_CHECK(store.value()->append(RecordType::policy_set, policy_payload(3)).ok());
    PFF_CHECK_EQ(store.value()->last_sequence(), std::uint64_t{3});
  }
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{3});
}

PFF_TEST(store, a_snapshot_before_the_load_does_not_wipe_the_store) {
  TempDir dir("snapshot-first");
  PFF_REQUIRE(store_policy(dir, 1));
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    const Status status = store.value()->write_snapshot(DurableState{});
    PFF_CHECK(!status.ok());
    PFF_CHECK_EQ(status.reason, Reason::state_inconsistent);
  }
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{1});
}

PFF_TEST(store, a_corrupt_store_accepts_no_append_and_no_snapshot) {
  TempDir dir("corrupt-write");
  PFF_REQUIRE(store_policy(dir, 1));
  std::vector<std::byte> bytes = dir.read_raw("fabric.journal");
  PFF_REQUIRE(bytes.size() > 6);
  bytes[bytes.size() - 6] ^= std::byte{0x01};
  dir.write_raw("fabric.journal", bytes);
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    PFF_CHECK_EQ(store.value()->load().status().reason, Reason::integrity_failure);
    PFF_CHECK(!store.value()->append(RecordType::policy_set, policy_payload(2)).ok());
    PFF_CHECK(!store.value()->write_snapshot(DurableState{}).ok());
  }
  PFF_CHECK(dir.read_raw("fabric.journal") == bytes);
  PFF_CHECK(!std::filesystem::exists(dir.file("fabric.snapshot")));
}

PFF_TEST(store, a_second_load_reports_each_record_once) {
  TempDir dir("load-twice");
  PFF_REQUIRE(store_policy(dir, 1));
  auto store = Store::open(writer(dir));
  PFF_REQUIRE(store.ok());
  PFF_CHECK(store.value()->load().ok());
  PFF_CHECK(store.value()->load().ok());
  PFF_CHECK_EQ(store.value()->recovery().records_replayed, std::size_t{1});
}

// ---- inspection ------------------------------------------------------------

PFF_TEST(store, an_inspection_reads_a_write_protected_journal) {
  TempDir dir("inspect-protected");
  PFF_REQUIRE(store_policy(dir, 1));
  set_writable(dir.file("fabric.journal"), false);
  {
    auto store = Store::open(inspector(dir));
    PFF_CHECK(store.ok());
    if (store.ok()) {
      auto state = store.value()->load();
      PFF_CHECK(state.ok() && state.value().has_policy);
      PFF_CHECK(!store.value()->recovery().journal_absent);
      PFF_CHECK(store.value()->recovery().inspection_only);
    }
  }
  set_writable(dir.file("fabric.journal"), true);
}

PFF_TEST(store, an_inspection_of_a_missing_directory_is_a_failure_and_creates_nothing) {
  TempDir root("inspect-missing");
  StoreOptions options;
  options.directory = root.file("nowhere");
  options.inspection_only = true;
  PFF_CHECK(!Store::open(options).ok());
  PFF_CHECK(!std::filesystem::exists(options.directory));
  options.create_directory = false;
  PFF_CHECK(!Store::open(options).ok());
  // A directory that does not exist is not one that somebody else owns.
  options.inspection_only = false;
  auto missing = Store::open(options);
  PFF_CHECK(!missing.ok());
  PFF_CHECK(missing.status().reason != Reason::directory_locked);
}

// ---- the journal behind a snapshot -----------------------------------------

PFF_TEST(store, a_write_protected_journal_does_not_end_the_store_at_a_snapshot) {
  TempDir dir("protected-reset");
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    PFF_REQUIRE(store.value()->append(RecordType::policy_set, policy_payload(1)).ok());
    auto state = store.value()->load();
    PFF_REQUIRE(state.ok());
    set_writable(dir.file("fabric.journal"), false);
    const bool written = store.value()->write_snapshot(state.value()).ok();
    set_writable(dir.file("fabric.journal"), true);
    PFF_CHECK(written);
    // The old code stood here without a journal.
    PFF_REQUIRE(written);
    PFF_CHECK(store.value()->append(RecordType::policy_set, policy_payload(2)).ok());
  }
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{2});
}

#if defined(_WIN32)

PFF_TEST(store, a_journal_that_cannot_be_emptied_stays_usable) {
  TempDir dir("mapped-reset");
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    PFF_REQUIRE(store.value()->append(RecordType::policy_set, policy_payload(1)).ok());
    auto state = store.value()->load();
    PFF_REQUIRE(state.ok());
    {
      // Another program has the journal mapped: it can grow and not shrink.
      Holder reader(dir.file("fabric.journal"), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE);
      PFF_REQUIRE(reader.open());
      const HANDLE mapping =
          ::CreateFileMappingW(reader.handle(), nullptr, PAGE_READONLY, 0, 0, nullptr);
      PFF_REQUIRE(mapping != nullptr);
      PFF_CHECK(!store.value()->write_snapshot(state.value()).ok());
      PFF_CHECK(store.value()->append(RecordType::policy_set, policy_payload(2)).ok());
      ::CloseHandle(mapping);
    }
    PFF_CHECK(store.value()->append(RecordType::policy_set, policy_payload(3)).ok());
  }
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{3});
}

// ---- a failed append -------------------------------------------------------

PFF_TEST(store, a_failed_append_leaves_nothing_for_the_next_record_to_follow) {
  TempDir dir("failed-append");
  const std::vector<std::byte> set = encode_set_record(large_set(3));
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    PFF_REQUIRE(store.value()->append(RecordType::policy_set, policy_payload(1)).ok());
    const std::uint64_t end = store.value()->journal_bytes();
    {
      // The last bytes of the record cannot be written, the ones before can.
      Holder other(dir.file("fabric.journal"), GENERIC_READ | GENERIC_WRITE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE);
      PFF_REQUIRE(other.open());
      const auto start = static_cast<DWORD>(end + set.size());
      PFF_REQUIRE(::LockFile(other.handle(), start, 0, 4096, 0) != 0);
      PFF_CHECK(!store.value()->append(RecordType::alternate_set_put, set).ok());
      static_cast<void>(::UnlockFile(other.handle(), start, 0, 4096, 0));
    }
    PFF_CHECK_EQ(store.value()->last_sequence(), std::uint64_t{1});
    PFF_CHECK(store.value()->append(RecordType::policy_set, policy_payload(2)).ok());
  }
  auto store = Store::open(writer(dir));
  PFF_REQUIRE(store.ok());
  auto state = store.value()->load();
  PFF_CHECK(state.ok());
  if (state.ok()) {
    PFF_CHECK_EQ(state.value().policy.generation.value(), std::uint64_t{2});
    PFF_CHECK(state.value().sets.empty());
  }
}

// ---- a file that is held is not a file that is missing ----------------------

PFF_TEST(store, a_held_journal_is_not_an_empty_journal) {
  TempDir dir("held-journal");
  PFF_REQUIRE(store_policy(dir, 1));
  {
    Holder other(dir.file("fabric.journal"), GENERIC_READ, 0);
    PFF_REQUIRE(other.open());
    auto store = Store::open(inspector(dir));
    PFF_CHECK(!store.ok());
    PFF_CHECK_EQ(store.status().reason, Reason::io_failure);
  }
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{1});
}

PFF_TEST(store, a_journal_held_for_moments_is_never_emptied) {
  TempDir dir("held-moments");
  PFF_REQUIRE(store_policy(dir, 1));
  const std::filesystem::path journal = dir.file("fabric.journal");
  const std::uint64_t size = std::filesystem::file_size(journal);
  std::atomic<bool> stop{false};
  std::thread scanner([&journal, &stop] {
    while (!stop.load()) {
      Holder other(journal, GENERIC_READ, 0);
    }
  });
  bool emptied = false;
  for (int round = 0; round < 3000 && !emptied; ++round) {
    { auto store = Store::open(writer(dir)); }
    std::error_code ec;
    const std::uint64_t now = std::filesystem::file_size(journal, ec);
    emptied = !ec && now != size;
  }
  stop.store(true);
  scanner.join();
  PFF_CHECK(!emptied);
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{1});
}

PFF_TEST(store, a_snapshot_that_cannot_be_examined_is_not_a_missing_snapshot) {
  TempDir dir("unreadable-present");
  PFF_REQUIRE(store_snapshot(dir, 5));
  {
    // Marked for deletion by a program that still holds it: present, and closed
    // to everybody else until that program takes the mark back.
    Holder other(dir.file("fabric.snapshot"), GENERIC_READ | DELETE,
                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    PFF_REQUIRE(other.open());
    FILE_DISPOSITION_INFO mark{};
    mark.DeleteFile = TRUE;
    PFF_REQUIRE(::SetFileInformationByHandle(other.handle(), FileDispositionInfo, &mark,
                                             sizeof(mark)) != 0);
    {
      auto store = Store::open(writer(dir));
      PFF_CHECK(store.ok());
      if (store.ok()) {
        PFF_CHECK(!store.value()->load().ok());
      }
    }
    mark.DeleteFile = FALSE;
    PFF_CHECK(::SetFileInformationByHandle(other.handle(), FileDispositionInfo, &mark,
                                           sizeof(mark)) != 0);
  }
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{5});
}

#endif

// ---- controls --------------------------------------------------------------

PFF_TEST(store, a_crash_between_snapshot_and_journal_reset_replays_nothing_twice) {
  TempDir dir("crash-between");
  std::vector<std::byte> journal;
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    PFF_REQUIRE(store.value()->append(RecordType::policy_set, policy_payload(1)).ok());
    PFF_REQUIRE(store.value()
                    ->append(RecordType::fence_recorded,
                             encode_fence_record(fence_record(1, Reason::path_fenced)))
                    .ok());
    journal = dir.read_raw("fabric.journal");
    auto state = store.value()->load();
    PFF_REQUIRE(state.ok());
    PFF_REQUIRE(store.value()->write_snapshot(state.value()).ok());
  }
  dir.write_raw("fabric.journal", journal);
  {
    auto store = Store::open(writer(dir));
    PFF_REQUIRE(store.ok());
    auto state = store.value()->load();
    PFF_REQUIRE(state.ok());
    PFF_CHECK_EQ(state.value().fences.size(), std::size_t{1});
    PFF_CHECK_EQ(store.value()->recovery().records_skipped, std::size_t{2});
    PFF_CHECK(store.value()->append(RecordType::policy_set, policy_payload(2)).ok());
  }
  PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{2});
}

PFF_TEST(store, a_journal_cut_at_any_byte_gives_back_the_records_before_the_cut) {
  TempDir dir("cut-anywhere");
  PFF_REQUIRE(store_policy(dir, 1));
  const std::size_t first = dir.read_raw("fabric.journal").size();
  PFF_REQUIRE(store_policy(dir, 2));
  const std::vector<std::byte> whole = dir.read_raw("fabric.journal");
  for (std::size_t length = 0; length < whole.size(); ++length) {
    dir.write_raw("fabric.journal",
                  std::vector<std::byte>(whole.begin(),
                                         whole.begin() + static_cast<std::ptrdiff_t>(length)));
    PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{length < first ? 0u : 1u});
    // The next record takes the place of the one that was cut.
    PFF_CHECK(store_policy(dir, 3));
    PFF_CHECK_EQ(stored_policy(dir), std::uint64_t{3});
  }
}

PFF_TEST_MAIN()
