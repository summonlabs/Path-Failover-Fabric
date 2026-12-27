// Contract suite of the coordinator: what is saved, what is revoked, which
// observation counts, what a decision may be used for and what a restart keeps.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "../framework.hpp"
#include "../support.hpp"
#include "../tmpdir.hpp"
#include "pff/fabric.hpp"
#include "pff/store.hpp"

using namespace pff;
using pfftest::TempDir;

namespace {

const PathId kIncumbent = PathId::from_value(1);
const AlternateSetId kSet = AlternateSetId::from_value(7);

FabricOptions options_for(const TempDir& dir, bool compaction = true) {
  FabricOptions options;
  options.directory = dir.path();
  options.enable_compaction = compaction;
  return options;
}

PathId path_at(std::size_t index) { return PathId::from_value(100 + index); }

// Three healthy members; the canonical order is 100, 101, 102.
AlternateSet make_set(const AuthorityVector& authority, std::uint64_t generation) {
  AlternateSet set;
  set.id = kSet;
  set.generation = Generation::from_value(generation);
  set.completeness = SetCompleteness::complete;
  for (std::size_t index = 0; index < 3; ++index) {
    AlternateCandidate candidate = pfftest::make_candidate(
        path_at(index), static_cast<std::uint32_t>(index), authority);
    candidate.evidence.health_ppm = 900000 - static_cast<std::int64_t>(index);
    set.candidates.push_back(candidate);
  }
  return set;
}

// The adjacent systems supply everything under the authority the runtime holds.
Status install(Fabric& fabric, std::uint32_t retained = 64) {
  const AuthorityVector before = fabric.authority();
  AuthorityVector advance;
  advance.topology = Generation::from_value(before.topology.value() + 1);
  advance.path_authority = Generation::from_value(before.path_authority.value() + 1);
  Status status = fabric.set_authority(advance);
  if (!status.ok()) {
    return status;
  }
  FailoverPolicy policy = pfftest::make_policy(before.policy.value() + 1);
  policy.max_retained_attempts = retained;
  status = fabric.apply_policy(policy);
  if (!status.ok()) {
    return status;
  }
  status = fabric.apply_obligations(pfftest::make_obligations(before.obligations.value() + 1));
  if (!status.ok()) {
    return status;
  }
  const auto known = fabric.alternate_set(kSet);
  return fabric.apply_alternate_set(
      make_set(fabric.authority(), known.ok() ? known.value().generation.value() + 1 : 1));
}

PathEvidence observation(PathId path, const AuthorityVector& authority, std::uint64_t sequence) {
  PathEvidence evidence = pfftest::make_candidate(path, 0, authority).evidence;
  evidence.observation_seq = sequence;
  return evidence;
}

EffectEvidence verified(PathId path, const AuthorityVector& authority, std::uint64_t sequence) {
  EffectEvidence effect;
  effect.id = EvidenceId::from_value(9000 + sequence);
  effect.path = path;
  effect.observation_seq = sequence;
  effect.effect_verified = true;
  effect.observed_under = authority;
  return effect;
}

// Asks for a promotion and returns the attempt, or an absent identity.
AttemptId promote(Fabric& fabric) {
  auto result = fabric.begin_promotion(kIncumbent, IncumbentCondition::failed, kSet);
  return result.ok() && result.value().authorized() ? result.value().grant.attempt
                                                    : AttemptId::absent();
}

PathId target_of(Fabric& fabric, AttemptId attempt) {
  const auto record = fabric.attempt(attempt);
  return record.ok() ? record.value().selected : PathId::absent();
}

bool is_in_state(Fabric& fabric, AttemptId attempt, AttemptState state) {
  const auto record = fabric.attempt(attempt);
  return record.ok() && record.value().state == state;
}

// Asks with a whole request where the runtime can take one.
template <typename F>
Result<PromotionAuthorization> promote_as_requested(F& fabric, const PromotionRequest& request) {
  if constexpr (requires { fabric.begin_promotion(request); }) {
    return fabric.begin_promotion(request);
  } else {
    return fabric.begin_promotion(request.incumbent, request.condition, request.set);
  }
}

// ---- journals close to their bound -----------------------------------------

constexpr std::size_t kFrame = journal_header_bytes + journal_trailer_bytes;

std::size_t attempt_size() { return kFrame + encode_attempt_record(AttemptRecord{}).size(); }

std::size_t epoch_size() {
  return kFrame + encode_epoch_record(AuthorityVector{}, 0, 0, 0, 0).size();
}

AlternateSet filler(std::uint64_t generation, std::size_t members) {
  AlternateSet set;
  set.id = AlternateSetId::from_value(60);
  set.generation = Generation::from_value(generation);
  const AuthorityVector authority = pfftest::make_authority(1, 1, 1, 1, 1, 1);
  for (std::size_t index = 0; index < members; ++index) {
    set.candidates.push_back(
        pfftest::make_candidate(PathId::from_value(50000 + index), 0, authority));
  }
  return set;
}

// How many members the next filler may have when `room` bytes must stay free.
// Returns false when not even an empty set fits any more.
bool next_filler(std::size_t free_bytes, std::size_t room, std::size_t& members) {
  const std::size_t empty = kFrame + encode_set_record(filler(1, 0)).size();
  const std::size_t each = kFrame + encode_set_record(filler(1, 1)).size() - empty;
  if (free_bytes < room + empty) {
    return false;
  }
  members = std::min<std::size_t>(512, (free_bytes - room - empty) / each);
  return true;
}

// Raw journal bytes, one valid record after the other.
class RawJournal {
 public:
  void add(RecordType type, const std::vector<std::byte>& payload) {
    const std::vector<std::byte> record = encode_journal_record(
        type, ++sequence_, std::span<const std::byte>(payload.data(), payload.size()));
    bytes_.insert(bytes_.end(), record.begin(), record.end());
  }

  // Leaves at least `room` bytes below the bound and fewer than 49 more.
  void fill(std::size_t room) {
    bytes_.reserve(limits::max_journal_bytes);
    const std::vector<std::byte> large = encode_set_record(filler(1, 512));
    std::size_t members = 0;
    while (next_filler(limits::max_journal_bytes - bytes_.size(), room, members)) {
      add(RecordType::alternate_set_put,
          members == 512 ? large : encode_set_record(filler(1, members)));
    }
  }

  void write(const TempDir& dir) const {
    std::ofstream stream(dir.file("fabric.journal"), std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes_.data()),
                 static_cast<std::streamsize>(bytes_.size()));
  }

 private:
  std::vector<std::byte> bytes_;
  std::uint64_t sequence_ = 0;
};

// A directory whose journal has about 32 KiB left, enough to work in.
void write_nearly_full_journal(const TempDir& dir) {
  RawJournal journal;
  journal.fill(32768);
  journal.write(dir);
}

// Uses the journal of a running fabric up until `room` bytes are left.
bool leave_room(Fabric& fabric, const TempDir& dir, std::size_t room) {
  std::size_t members = 0;
  for (;;) {
    std::error_code error;
    const auto used =
        static_cast<std::size_t>(std::filesystem::file_size(dir.file("fabric.journal"), error));
    if (error || used > limits::max_journal_bytes) {
      return false;
    }
    if (!next_filler(limits::max_journal_bytes - used, room, members)) {
      return true;
    }
    const auto known = fabric.alternate_set(AlternateSetId::from_value(60));
    const std::uint64_t generation = known.ok() ? known.value().generation.value() + 1 : 1;
    if (!fabric.apply_alternate_set(filler(generation, members)).ok()) {
      return false;
    }
  }
}

// A folder in the place of the staging file: no snapshot can be written.
void block_snapshots(const TempDir& dir) {
  std::error_code error;
  std::filesystem::create_directories(dir.file("fabric.snapshot.tmp") / "occupied", error);
}

void unblock_snapshots(const TempDir& dir) {
  std::error_code error;
  std::filesystem::remove_all(dir.file("fabric.snapshot.tmp"), error);
}

AttemptRecord saved_attempt(std::uint64_t id, AttemptState state) {
  AttemptRecord attempt;
  attempt.id = AttemptId::from_value(id);
  attempt.epoch = Epoch::from_value(1);
  attempt.boot = BootId::from_value(5);
  attempt.incumbent = kIncumbent;
  attempt.selected = path_at(0);
  attempt.set = kSet;
  attempt.set_generation = Generation::from_value(1);
  attempt.basis = pfftest::make_authority(1, 1, 1, 1, 1, 5);
  attempt.state = state;
  attempt.begin_sequence = 2;
  return attempt;
}

}  // namespace

// ---- saved before it holds -------------------------------------------------

PFF_TEST(fabric, a_result_that_cannot_be_saved_leaves_the_attempt_authorized) {
  TempDir dir("unsaved-result");
  write_nearly_full_journal(dir);
  auto fabric = Fabric::open(options_for(dir, false));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  const AttemptId attempt = promote(runtime);
  PFF_REQUIRE(attempt.valid());
  PFF_REQUIRE(leave_room(runtime, dir, attempt_size() - 60));

  const EffectEvidence effect = verified(target_of(runtime, attempt), runtime.authority(), 5);
  PFF_CHECK(!runtime.record_effect(attempt, effect).ok());
  PFF_CHECK(is_in_state(runtime, attempt, AttemptState::authorized));
  PFF_CHECK(!runtime.rollback(attempt, observation(kIncumbent, runtime.authority(), 5)).ok());
  PFF_CHECK(is_in_state(runtime, attempt, AttemptState::authorized));
  PFF_CHECK(!runtime.abandon_attempt(attempt, Reason::no_active_attempt).ok());
  PFF_CHECK(is_in_state(runtime, attempt, AttemptState::authorized));
  PFF_CHECK_EQ(runtime.active_attempt_count(), std::size_t{1});
}

PFF_TEST(fabric, authority_that_cannot_be_saved_is_not_in_force) {
  TempDir dir("unsaved-authority");
  write_nearly_full_journal(dir);
  auto fabric = Fabric::open(options_for(dir, false));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  PFF_REQUIRE(leave_room(runtime, dir, epoch_size() - 60));

  const AuthorityVector before = runtime.authority();
  AuthorityVector next = before;
  next.topology = Generation::from_value(before.topology.value() + 1);
  PFF_CHECK(!runtime.set_authority(next).ok());
  PFF_CHECK(runtime.authority() == before);
  // The same advance again is still not saved, so it is not confirmed either.
  PFF_CHECK(!runtime.set_authority(next).ok());
}

PFF_TEST(fabric, a_claim_that_cannot_be_granted_does_not_stay_active) {
  TempDir dir("unsaved-grant");
  write_nearly_full_journal(dir);
  auto fabric = Fabric::open(options_for(dir, false));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  PFF_REQUIRE(leave_room(runtime, dir, attempt_size() + 10));

  PFF_CHECK(!runtime.begin_promotion(kIncumbent, IncumbentCondition::failed, kSet).ok());
  PFF_CHECK_EQ(runtime.active_attempt_count(), std::size_t{0});
}

PFF_TEST(fabric, a_repeated_report_completes_the_lineage_of_a_saved_commit) {
  TempDir dir("owed-lineage");
  write_nearly_full_journal(dir);
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  const AttemptId attempt = promote(runtime);
  PFF_REQUIRE(attempt.valid());
  PFF_REQUIRE(leave_room(runtime, dir, attempt_size() + 10));
  block_snapshots(dir);

  const PathId selected = target_of(runtime, attempt);
  const EffectEvidence effect = verified(selected, runtime.authority(), 5);
  PFF_CHECK(!runtime.record_effect(attempt, effect).ok());
  unblock_snapshots(dir);
  PFF_CHECK(runtime.record_effect(attempt, effect).ok());
  const std::vector<LineageEntry> lineage = runtime.lineage(8);
  PFF_REQUIRE(lineage.size() == 1);
  PFF_CHECK(lineage[0].outcome == PromotionOutcome::promoted);
  PFF_CHECK(lineage[0].selected == selected);
  PFF_CHECK_EQ(runtime.record_effect(attempt, effect).reason, Reason::attempt_already_committed);
}

PFF_TEST(fabric, a_full_journal_is_compacted_and_not_a_dead_end) {
  TempDir dir("full-journal");
  {
    RawJournal journal;
    journal.fill(0);
    journal.write(dir);
  }
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  PFF_CHECK(install(*fabric.value()).ok());
  PFF_CHECK(promote(*fabric.value()).valid());
}

PFF_TEST(fabric, a_failed_snapshot_does_not_turn_a_grant_into_an_error) {
  TempDir dir("failed-snapshot");
  FabricOptions options = options_for(dir);
  options.compaction_journal_bytes = 1;
  auto fabric = Fabric::open(options);
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  block_snapshots(dir);
  const AttemptId attempt = promote(runtime);
  PFF_CHECK(attempt.valid());
  PFF_CHECK(runtime
                .record_effect(attempt, verified(target_of(runtime, attempt),
                                                 runtime.authority(), 5))
                .ok());
}

PFF_TEST(fabric, snapshots_are_counted_and_the_recovery_report_stays) {
  TempDir dir("snapshot-count");
  FabricOptions options = options_for(dir);
  options.compaction_journal_bytes = 1;
  auto fabric = Fabric::open(options);
  PFF_REQUIRE(fabric.ok());
  PFF_REQUIRE(install(*fabric.value()).ok());
  PFF_CHECK(fabric.value()->stats().snapshots_written >= 4);
  // The report describes what opening found, not what was written since.
  PFF_CHECK(!fabric.value()->recovery().snapshot_loaded);
}

PFF_TEST(fabric, a_reason_outside_the_vocabulary_never_reaches_the_journal) {
  TempDir dir("unknown-reason");
  const Reason unknown = static_cast<Reason>(max_reason_value + 1);
  {
    auto fabric = Fabric::open(options_for(dir));
    PFF_REQUIRE(fabric.ok());
    Fabric& runtime = *fabric.value();
    PFF_REQUIRE(install(runtime).ok());
    PFF_CHECK(!runtime.fence_path(PathId::from_value(900), unknown).ok());
    const AttemptId attempt = promote(runtime);
    PFF_REQUIRE(attempt.valid());
    PFF_CHECK(!runtime.fence_all(unknown).ok());
    PFF_CHECK(!runtime.abandon_attempt(attempt, unknown).ok());
    PFF_CHECK(is_in_state(runtime, attempt, AttemptState::authorized));
  }
  PFF_CHECK(Fabric::open(options_for(dir)).ok());
}

// ---- restart ---------------------------------------------------------------

PFF_TEST(fabric, a_start_that_ends_early_leaves_no_interrupted_attempt_without_a_fence) {
  TempDir dir("fence-first");
  {
    RawJournal journal;
    journal.add(RecordType::epoch_advance,
                encode_epoch_record(pfftest::make_authority(1, 1, 1, 1, 1, 5), 1, 0, 0, 0));
    journal.add(RecordType::attempt_begin,
                encode_attempt_record(saved_attempt(1, AttemptState::authorized)));
    journal.fill(epoch_size() + attempt_size() + 5);
    journal.write(dir);
  }
  // The journal takes two of the three records of this start, then it ends.
  PFF_CHECK(!Fabric::open(options_for(dir, false)).ok());
  const auto fenced = [](const std::vector<FenceRecord>& fences) {
    return std::any_of(fences.begin(), fences.end(), [](const FenceRecord& fence) {
      return fence.attempt == AttemptId::from_value(1) && fence.reason == Reason::restart_fenced;
    });
  };
  {
    StoreOptions inspection;
    inspection.directory = dir.path();
    inspection.inspection_only = true;
    inspection.create_directory = false;
    auto store = Store::open(inspection);
    PFF_REQUIRE(store.ok());
    const auto state = store.value()->load();
    PFF_REQUIRE(state.ok() && state.value().attempts.size() == 1);
    PFF_CHECK(is_active_state(state.value().attempts[0].state) || fenced(state.value().fences));
  }
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  PFF_CHECK(is_in_state(*fabric.value(), AttemptId::from_value(1), AttemptState::interrupted));
  PFF_CHECK(fenced(fabric.value()->fences()));
}

PFF_TEST(fabric, a_commit_without_its_lineage_entry_is_completed_at_the_next_start) {
  TempDir dir("lineage-gap");
  {
    AttemptRecord reverted = saved_attempt(2, AttemptState::committed);
    reverted.incumbent = path_at(0);
    reverted.selected = kIncumbent;
    reverted.terminal_reason = Reason::authority_current;
    RawJournal journal;
    journal.add(RecordType::epoch_advance,
                encode_epoch_record(pfftest::make_authority(1, 1, 1, 1, 1, 5), 1, 0, 0, 0));
    journal.add(RecordType::attempt_state,
                encode_attempt_record(saved_attempt(1, AttemptState::committed)));
    journal.add(RecordType::attempt_begin, encode_attempt_record(reverted));
    journal.write(dir);
  }
  for (int start = 0; start < 2; ++start) {
    auto fabric = Fabric::open(options_for(dir));
    PFF_REQUIRE(fabric.ok());
    const std::vector<LineageEntry> lineage = fabric.value()->lineage(8);
    PFF_REQUIRE(lineage.size() == 2);
    PFF_CHECK(lineage[0].outcome == PromotionOutcome::promoted);
    PFF_CHECK(lineage[0].selected == path_at(0));
    PFF_CHECK(lineage[1].outcome == PromotionOutcome::reverted);
    PFF_CHECK(lineage[1].selected == kIncumbent);
  }
}

PFF_TEST(fabric, a_full_fence_table_stops_neither_a_restart_nor_a_revocation) {
  TempDir dir("full-fences");
  {
    DurableState state;
    state.authority = pfftest::make_authority(1, 1, 0, 0, 1, 5);
    state.restart_count = 1;
    state.attempt_sequence = 1;
    state.fence_sequence = limits::max_fences;
    state.attempts.push_back(saved_attempt(1, AttemptState::authorized));
    for (std::uint64_t index = 1; index <= limits::max_fences; ++index) {
      FenceRecord fence;
      fence.id = FenceId::from_value(index);
      fence.path = PathId::from_value(70000 + index);
      fence.reason = Reason::path_fenced;
      state.fences.push_back(fence);
    }
    StoreOptions options;
    options.directory = dir.path();
    auto store = Store::open(options);
    PFF_REQUIRE(store.ok());
    PFF_REQUIRE(store.value()->load().ok());
    PFF_REQUIRE(store.value()->write_snapshot(state).ok());
  }
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_CHECK(is_in_state(runtime, AttemptId::from_value(1), AttemptState::interrupted));
  PFF_REQUIRE(install(runtime).ok());
  const AttemptId attempt = promote(runtime);
  PFF_REQUIRE(attempt.valid());
  PFF_CHECK(
      runtime.apply_policy(pfftest::make_policy(runtime.authority().policy.value() + 1)).ok());
  PFF_CHECK(is_in_state(runtime, attempt, AttemptState::fenced));
  PFF_CHECK_EQ(runtime.fences().size(), limits::max_fences);
}

PFF_TEST(fabric, retained_attempts_stay_bounded_by_policy_and_across_a_restart) {
  TempDir dir("retained");
  {
    auto fabric = Fabric::open(options_for(dir));
    PFF_REQUIRE(fabric.ok());
    Fabric& runtime = *fabric.value();
    PFF_REQUIRE(install(runtime, 2).ok());
    for (int round = 0; round < 5; ++round) {
      const AttemptId attempt = promote(runtime);
      PFF_REQUIRE(attempt.valid());
      PFF_REQUIRE(runtime.abandon_attempt(attempt, Reason::no_active_attempt).ok());
    }
    PFF_CHECK(runtime.attempts().size() <= 2);
  }
  FabricOptions options = options_for(dir);
  options.max_retained_attempts = 2;
  auto fabric = Fabric::open(options);
  PFF_REQUIRE(fabric.ok());
  PFF_CHECK(fabric.value()->attempts().size() <= 2);
}

PFF_TEST(fabric, attempt_identities_never_start_again_at_the_end_of_their_range) {
  TempDir dir("identity-range");
  {
    RawJournal journal;
    journal.add(RecordType::epoch_advance,
                encode_epoch_record(pfftest::make_authority(1, 1, 0, 0, 1, 5), 1,
                                    std::numeric_limits<std::uint64_t>::max() - 3, 0, 0));
    journal.write(dir);
  }
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  AttemptId last = promote(runtime);
  PFF_REQUIRE(last.valid());
  PFF_REQUIRE(runtime.record_effect(last, verified(path_at(0), runtime.authority(), 5)).ok());
  const auto reverted = runtime.revert(last, observation(kIncumbent, runtime.authority(), 6));
  PFF_REQUIRE(reverted.ok());
  PFF_CHECK(reverted.value().attempt > last);
  last = reverted.value().attempt;
  // Whatever is left of the range is used in order, then the fabric refuses.
  for (int round = 0; round < 4; ++round) {
    const auto next = runtime.begin_promotion(kIncumbent, IncumbentCondition::failed, kSet);
    if (!next.ok()) {
      PFF_CHECK_EQ(next.status().code, Code::exhausted);
      return;
    }
    PFF_REQUIRE(next.value().authorized());
    PFF_CHECK(next.value().grant.attempt > last);
    last = next.value().grant.attempt;
    PFF_REQUIRE(runtime.abandon_attempt(last, Reason::no_active_attempt).ok());
  }
  PFF_CHECK_MSG(false, "the range did not end");
}

// ---- which observation counts ----------------------------------------------

PFF_TEST(fabric, a_newer_observation_decides_over_the_one_the_set_was_declared_with) {
  TempDir dir("newer-observation");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  PathEvidence down = observation(path_at(0), runtime.authority(), 2);
  down.reachability = Reachability::unreachable;
  PFF_REQUIRE(runtime.apply_evidence(down).ok());

  const AttemptId attempt = promote(runtime);
  PFF_REQUIRE(attempt.valid());
  PFF_CHECK(target_of(runtime, attempt) == path_at(1));
  // A verified effect keeps what was observed about the quality of the path.
  PFF_REQUIRE(
      runtime.record_effect(attempt, verified(path_at(1), runtime.authority(), 5)).ok());
  const auto kept = runtime.evidence(path_at(1));
  PFF_REQUIRE(kept.ok());
  PFF_CHECK_EQ(kept.value().health_ppm, std::int64_t{899999});
  PFF_CHECK_EQ(kept.value().observation_seq, std::uint64_t{5});
}

PFF_TEST(fabric, an_outdated_observation_does_not_replace_a_current_one) {
  TempDir dir("outdated-observation");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  PathEvidence down = observation(path_at(0), runtime.authority(), 2);
  down.reachability = Reachability::unreachable;
  PFF_REQUIRE(runtime.apply_evidence(down).ok());
  AuthorityVector old = runtime.authority();
  old.boot = BootId::from_value(old.boot.value() ^ 1u);
  PFF_CHECK(!runtime.apply_evidence(observation(path_at(0), old, 90)).ok());
  const auto kept = runtime.evidence(path_at(0));
  PFF_CHECK(kept.ok() && kept.value().reachability == Reachability::unreachable);
}

PFF_TEST(fabric, a_path_with_a_newer_bad_observation_is_not_given_the_transition_back) {
  TempDir dir("bad-incumbent");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  PathEvidence down = observation(kIncumbent, runtime.authority(), 10);
  down.reachability = Reachability::unreachable;
  PFF_REQUIRE(runtime.apply_evidence(down).ok());

  const AttemptId attempt = promote(runtime);
  PFF_REQUIRE(attempt.valid());
  PFF_CHECK_EQ(runtime.rollback(attempt, observation(kIncumbent, runtime.authority(), 7)).reason,
               Reason::rollback_incumbent_invalid);
  PFF_REQUIRE(runtime
                  .record_effect(attempt, verified(target_of(runtime, attempt),
                                                   runtime.authority(), 5))
                  .ok());
  PFF_CHECK(!runtime.revert(attempt, observation(kIncumbent, runtime.authority(), 7)).ok());
  // An observation newer than the bad one is fresh validation.
  PFF_CHECK(runtime.revert(attempt, observation(kIncumbent, runtime.authority(), 11)).ok());
}

// ---- what revokes, what is refused -----------------------------------------

PFF_TEST(fabric, a_path_the_newer_set_no_longer_offers_is_not_committed) {
  for (const bool removed : {false, true}) {
    TempDir dir("withdrawn");
    auto fabric = Fabric::open(options_for(dir));
    PFF_REQUIRE(fabric.ok());
    Fabric& runtime = *fabric.value();
    PFF_REQUIRE(install(runtime).ok());
    const AttemptId attempt = promote(runtime);
    PFF_REQUIRE(target_of(runtime, attempt) == path_at(0));
    AlternateSet newer = make_set(runtime.authority(), 2);
    if (removed) {
      newer.candidates.erase(newer.candidates.begin());
    } else {
      newer.candidates[0].withdrawn = true;
    }
    PFF_REQUIRE(runtime.apply_alternate_set(newer).ok());
    PFF_CHECK(is_in_state(runtime, attempt, AttemptState::fenced));
    PFF_CHECK(
        !runtime.record_effect(attempt, verified(path_at(0), runtime.authority(), 5)).ok());
  }
}

PFF_TEST(fabric, a_newer_set_that_still_offers_the_path_leaves_the_attempt_alone) {
  TempDir dir("still-offered");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  const AttemptId attempt = promote(runtime);
  PFF_REQUIRE(attempt.valid());
  PFF_REQUIRE(runtime.apply_alternate_set(make_set(runtime.authority(), 2)).ok());
  PFF_CHECK(runtime.record_effect(attempt, verified(path_at(0), runtime.authority(), 5)).ok());
}

PFF_TEST(fabric, a_set_generation_reused_with_other_observations_is_a_conflict) {
  TempDir dir("set-reuse");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  const AlternateSet installed = make_set(runtime.authority(), 1);
  PFF_CHECK(runtime.apply_alternate_set(installed).ok());
  AlternateSet other = installed;
  other.candidates[0].evidence.reachability = Reachability::unreachable;
  PFF_CHECK_EQ(runtime.apply_alternate_set(other).reason, Reason::generation_conflict);
  other = installed;
  other.candidates[1].authority.epoch = Epoch::from_value(77);
  PFF_CHECK_EQ(runtime.apply_alternate_set(other).reason, Reason::generation_conflict);
}

PFF_TEST(fabric, a_request_that_names_other_generations_is_refused) {
  TempDir dir("request-basis");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  PFF_REQUIRE(install(runtime).ok());
  const AuthorityVector now = runtime.authority();
  PromotionRequest current;
  current.incumbent = kIncumbent;
  current.set = kSet;
  current.set_generation = Generation::from_value(2);
  current.policy_generation = now.policy;
  current.obligations_generation = now.obligations;
  current.topology_generation = now.topology;
  current.path_authority_generation = now.path_authority;
  current.epoch = now.epoch;
  current.boot = now.boot;

  const auto refused_as = [&](const PromotionRequest& request, PromotionOutcome outcome) {
    const auto answer = promote_as_requested(runtime, request);
    PFF_REQUIRE(answer.ok());
    PFF_CHECK(answer.value().decision.outcome == outcome);
    PFF_CHECK(answer.value().decision.authority_kind == AuthorityKind::recommendation);
    PFF_CHECK_EQ(runtime.attempts().size(), std::size_t{0});
  };
  Generation PromotionRequest::*const generations[] = {
      &PromotionRequest::set_generation, &PromotionRequest::policy_generation,
      &PromotionRequest::obligations_generation, &PromotionRequest::topology_generation,
      &PromotionRequest::path_authority_generation};
  for (const auto generation : generations) {
    PromotionRequest request = current;
    request.*generation = Generation::from_value((current.*generation).value() - 1);
    refused_as(request, PromotionOutcome::refused_stale_authority);
    request.*generation = Generation::from_value((current.*generation).value() + 1);
    refused_as(request, PromotionOutcome::refused_conflict);
  }
  PromotionRequest request = current;
  request.epoch = Epoch::from_value(now.epoch.value() + 1);
  refused_as(request, PromotionOutcome::refused_conflict);
  request = current;
  request.boot = BootId::from_value(now.boot.value() ^ 1u);
  refused_as(request, PromotionOutcome::refused_stale_authority);

  const auto granted = promote_as_requested(runtime, current);
  PFF_CHECK(granted.ok() && granted.value().authorized());
}

PFF_TEST(fabric, a_refusal_is_not_a_grant_and_names_no_attempt_it_did_not_make) {
  TempDir dir("refusal-kind");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  const auto unknown = runtime.begin_promotion(kIncumbent, IncumbentCondition::failed,
                                               AlternateSetId::from_value(55));
  PFF_REQUIRE(unknown.ok());
  PFF_CHECK(unknown.value().decision.authority_kind == AuthorityKind::recommendation);
  PFF_CHECK(!unknown.value().decision.attempt.valid());
  for (std::size_t index = 0; index < 3; ++index) {
    PFF_REQUIRE(runtime.fence_path(path_at(index), Reason::path_fenced).ok());
  }
  const auto exhausted = runtime.begin_promotion(kIncumbent, IncumbentCondition::failed, kSet);
  PFF_REQUIRE(exhausted.ok());
  PFF_CHECK(exhausted.value().decision.outcome == PromotionOutcome::refused_proven_no_alternate);
  PFF_CHECK(exhausted.value().decision.authority_kind == AuthorityKind::recommendation);
}

PFF_TEST(fabric, an_undefined_incumbent_condition_promotes_nothing) {
  TempDir dir("condition");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  PFF_REQUIRE(install(*fabric.value()).ok());
  const auto answer =
      fabric.value()->begin_promotion(kIncumbent, static_cast<IncumbentCondition>(9), kSet);
  PFF_REQUIRE(answer.ok());
  PFF_CHECK(!answer.value().authorized());
  PFF_CHECK_EQ(answer.value().decision.reason, Reason::incumbent_not_failed);
}

PFF_TEST(fabric, a_regressed_path_authority_is_named_as_the_reason) {
  TempDir dir("regressed");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  PFF_REQUIRE(install(*fabric.value()).ok());
  AuthorityVector older = fabric.value()->authority();
  older.path_authority = Generation::absent();
  PFF_CHECK_EQ(fabric.value()->set_authority(older).reason,
               Reason::path_authority_generation_stale);
}

// ---- lineage and reversion -------------------------------------------------

PFF_TEST(fabric, lineage_names_the_decision_that_granted_the_attempt) {
  TempDir dir("lineage-decision");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  for (int ending = 0; ending < 3; ++ending) {
    const auto granted = runtime.begin_promotion(kIncumbent, IncumbentCondition::failed, kSet);
    PFF_REQUIRE(granted.ok() && granted.value().authorized());
    const Grant grant = granted.value().grant;
    // A recommendation in between is a decision of its own.
    PFF_REQUIRE(runtime.evaluate(kIncumbent, IncumbentCondition::failed, kSet).ok());
    if (ending == 0) {
      PFF_REQUIRE(runtime.abandon_attempt(grant.attempt, Reason::no_active_attempt).ok());
    } else if (ending == 1) {
      PFF_REQUIRE(
          runtime.rollback(grant.attempt, observation(kIncumbent, runtime.authority(), 4)).ok());
    } else {
      PFF_REQUIRE(
          runtime.record_effect(grant.attempt, verified(grant.path, runtime.authority(), 5)).ok());
    }
    const std::vector<LineageEntry> lineage = runtime.lineage(1);
    PFF_REQUIRE(lineage.size() == 1);
    PFF_CHECK(lineage[0].attempt == grant.attempt);
    PFF_CHECK(lineage[0].decision == granted.value().decision.id);
  }
}

PFF_TEST(fabric, a_reversion_goes_back_to_the_displaced_path_and_only_once) {
  TempDir dir("reversion");
  auto fabric = Fabric::open(options_for(dir));
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  const AttemptId attempt = promote(runtime);
  PFF_REQUIRE(attempt.valid());
  PFF_REQUIRE(runtime.record_effect(attempt, verified(path_at(0), runtime.authority(), 5)).ok());

  // A healthy path this promotion never displaced is not something to go back to.
  PFF_CHECK_EQ(runtime.revert(attempt, observation(path_at(2), runtime.authority(), 6))
                   .status()
                   .reason,
               Reason::rollback_no_prior_incumbent);
  const auto reverted = runtime.revert(attempt, observation(kIncumbent, runtime.authority(), 6));
  PFF_REQUIRE(reverted.ok());
  PFF_CHECK(reverted.value().set == kSet);
  PFF_CHECK_EQ(reverted.value().set_generation.value(), std::uint64_t{1});
  // The promotion is undone; undoing it again would report a transition that
  // never took place.
  PFF_CHECK_EQ(runtime.revert(attempt, observation(kIncumbent, runtime.authority(), 7))
                   .status()
                   .reason,
               Reason::attempt_superseded);
  PFF_CHECK_EQ(runtime.stats().reversions, std::uint64_t{1});
}

PFF_TEST(fabric, a_reversion_carries_the_weakest_provenance) {
  TempDir dir("reversion-provenance");
  FabricOptions options = options_for(dir);
  options.provenance = Provenance::real;
  auto fabric = Fabric::open(options);
  PFF_REQUIRE(fabric.ok());
  Fabric& runtime = *fabric.value();
  PFF_REQUIRE(install(runtime).ok());
  const AttemptId attempt = promote(runtime);
  PFF_REQUIRE(attempt.valid());
  PFF_REQUIRE(runtime.record_effect(attempt, verified(path_at(0), runtime.authority(), 5)).ok());
  const auto reverted = runtime.revert(attempt, observation(kIncumbent, runtime.authority(), 6));
  PFF_REQUIRE(reverted.ok());
  PFF_CHECK(reverted.value().provenance == Provenance::synthetic);
}

PFF_TEST_MAIN()
