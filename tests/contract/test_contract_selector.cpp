// Contract suite: promises of the selector and of the decision document.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "framework.hpp"
#include "pff/fabric.hpp"
#include "pff/selector.hpp"
#include "support.hpp"
#include "tmpdir.hpp"

using namespace pff;
using pfftest::Rng;
using pfftest::Scenario;

namespace {

Scenario surface(std::size_t count) {
  Scenario scenario;
  scenario.current = pfftest::make_authority(11, 12, 13, 14, 21, 0x1234);
  scenario.policy = pfftest::make_policy(13);
  scenario.obligations = pfftest::make_obligations(14);
  scenario.incumbent = PathId::from_value(1);
  scenario.set.id = AlternateSetId::from_value(5);
  scenario.set.generation = Generation::from_value(6);
  scenario.set.completeness = SetCompleteness::complete;
  for (std::size_t index = 0; index < count; ++index) {
    scenario.set.candidates.push_back(pfftest::make_candidate(
        PathId::from_value(100 + index), static_cast<std::uint32_t>(index), scenario.current));
  }
  return scenario;
}

PromotionDecision decide(const SelectionInput& input) {
  auto result = Selector::evaluate(input);
  PFF_CHECK(result.ok());
  return result.ok() ? std::move(result).value() : PromotionDecision{};
}

PromotionDecision decide(const Scenario& scenario) {
  return decide(pfftest::make_input(scenario, 1));
}

// Copies the assessment of one member; a member that is not in the document
// comes back without an identity.
CandidateAssessment assessment_of(const PromotionDecision& decision, std::uint64_t path) {
  for (const CandidateAssessment& assessment : decision.ranked) {
    if (assessment.path == PathId::from_value(path)) {
      return assessment;
    }
  }
  return CandidateAssessment{};
}

}  // namespace

PFF_TEST(selector, a_member_with_a_future_generation_is_never_called_promotable) {
  Scenario scenario = surface(2);
  scenario.set.candidates[0].authority.policy = Generation::from_value(99);
  const PromotionDecision decision = decide(scenario);
  PFF_CHECK(decision.outcome == PromotionOutcome::refused_conflict);
  PFF_CHECK(decision.reason == Reason::generation_conflict);
  const CandidateAssessment member = assessment_of(decision, 100);
  PFF_CHECK(member.path.valid());
  PFF_CHECK(member.authority == AuthorityClass::conflict);
  PFF_CHECK(member.verdict == CandidateVerdict::excluded);
  PFF_CHECK(member.reason == Reason::authority_conflict);
}

PFF_TEST(selector, a_member_excluded_by_an_earlier_gate_cannot_refuse_the_decision) {
  for (int variant = 0; variant < 3; ++variant) {
    Scenario scenario = surface(2);
    AlternateCandidate& gone = scenario.set.candidates[0];
    gone.authority.path_authority = Generation::from_value(99);
    Reason expected = Reason::none;
    if (variant == 0) {
      gone.withdrawn = true;
      expected = Reason::withdrawn;
    } else if (variant == 1) {
      scenario.fences.push_back(gone.path);
      expected = Reason::path_fenced;
    } else {
      scenario.incumbent = gone.path;
      expected = Reason::incumbent_is_self;
    }
    const PromotionDecision decision = decide(scenario);
    PFF_CHECK_MSG(decision.outcome == PromotionOutcome::authorized, to_string(expected));
    PFF_CHECK_MSG(decision.selected == PathId::from_value(101), to_string(expected));
    PFF_CHECK_MSG(assessment_of(decision, 100).reason == expected, to_string(expected));
  }
}

PFF_TEST(selector, members_with_future_generations_agree_with_the_reference_solver) {
  std::size_t conflicts = 0;
  for (std::uint64_t seed = 1; seed <= 400; ++seed) {
    Rng rng(seed);
    Scenario scenario = pfftest::make_scenario(rng, 1 + static_cast<std::size_t>(rng.below(8)),
                                               static_cast<std::uint32_t>(rng.below(8)));
    for (AlternateCandidate& candidate : scenario.set.candidates) {
      if (rng.chance(12)) {
        candidate.authority.topology = Generation::from_value(12);
      }
    }
    const SelectionInput input = pfftest::make_input(scenario, 7);
    const PromotionDecision decision = decide(input);
    const pfftest::ReferenceOutcome expected = pfftest::reference_solve(input);
    const std::string seed_text = "seed " + std::to_string(seed);
    PFF_CHECK_MSG(decision.outcome == expected.outcome, seed_text);
    PFF_CHECK_MSG(decision.selected == expected.selected, seed_text);
    PFF_CHECK_MSG(decision.ranked.size() == expected.verdicts.size(), seed_text);
    for (std::size_t i = 0; i < std::min(decision.ranked.size(), expected.verdicts.size()); ++i) {
      PFF_CHECK_MSG(decision.ranked[i].verdict == expected.verdicts[i], seed_text);
      PFF_CHECK_MSG(decision.ranked[i].reason == expected.reasons[i], seed_text);
    }
    if (expected.outcome == PromotionOutcome::refused_conflict) {
      ++conflicts;
    }
  }
  PFF_CHECK(conflicts > 20);
}

PFF_TEST(selector, evidence_observed_under_an_older_generation_is_not_promoted) {
  Scenario scenario = surface(2);
  scenario.set.candidates[0].evidence.observed_under.topology = Generation::from_value(10);
  const PromotionDecision decision = decide(scenario);
  PFF_CHECK(decision.outcome == PromotionOutcome::authorized);
  PFF_CHECK(decision.selected == PathId::from_value(101));
  const CandidateAssessment member = assessment_of(decision, 100);
  PFF_CHECK(member.verdict == CandidateVerdict::excluded);
  PFF_CHECK(member.reason == Reason::authority_stale);
  PFF_CHECK(member.authority == AuthorityClass::stale);

  // Old observations are no proof about the surface either.
  scenario.set.candidates.pop_back();
  const PromotionDecision alone = decide(scenario);
  PFF_CHECK(alone.outcome == PromotionOutcome::refused_stale_authority);
  PFF_CHECK(!alone.selected.valid());
}

PFF_TEST(selector, evidence_from_before_a_restart_is_not_promoted) {
  Scenario scenario = surface(1);
  scenario.set.candidates[0].evidence.observed_under.epoch = Epoch::from_value(20);
  scenario.set.candidates[0].evidence.observed_under.boot = BootId::from_value(0x9999);
  const PromotionDecision decision = decide(scenario);
  PFF_CHECK(decision.outcome == PromotionOutcome::refused_stale_authority);
  PFF_CHECK(!decision.selected.valid());
}

PFF_TEST(selector, evidence_without_a_generation_blocks_like_any_unknown) {
  Scenario scenario = surface(2);
  scenario.set.candidates[0].evidence.observed_under = AuthorityVector{};
  PromotionDecision decision = decide(scenario);
  PFF_CHECK(decision.outcome == PromotionOutcome::indeterminate_unknown_member);
  PFF_CHECK(!decision.selected.valid());
  PFF_CHECK(assessment_of(decision, 100).reason == Reason::authority_unknown);

  scenario.policy.allow_unknown_skip = true;
  decision = decide(scenario);
  PFF_CHECK(decision.selected == PathId::from_value(101));
  PFF_CHECK_EQ(decision.indeterminate_above.size(), std::size_t{1});
}

PFF_TEST(selector, evidence_of_a_future_generation_refuses_the_decision) {
  Scenario scenario = surface(2);
  scenario.set.candidates[1].evidence.observed_under.obligations = Generation::from_value(15);
  const PromotionDecision decision = decide(scenario);
  PFF_CHECK(decision.outcome == PromotionOutcome::refused_conflict);
  PFF_CHECK(!decision.selected.valid());
}

PFF_TEST(selector, an_undefined_observation_is_never_taken_as_good) {
  for (int field = 0; field < 4; ++field) {
    Scenario scenario = surface(1);
    PathEvidence& evidence = scenario.set.candidates[0].evidence;
    if (field == 0) {
      evidence.eligibility = static_cast<Eligibility>(7);
    } else if (field == 1) {
      evidence.freshness = static_cast<Freshness>(7);
    } else if (field == 2) {
      evidence.reachability = static_cast<Reachability>(7);
    } else {
      evidence.capacity = static_cast<CapacityClass>(7);
    }
    const PromotionDecision decision = decide(scenario);
    PFF_CHECK_MSG(!decision.selected.valid(), std::to_string(field));
    PFF_CHECK_MSG(decision.outcome == PromotionOutcome::refused_invalid_input,
                  std::to_string(field));
  }
}

PFF_TEST(selector, a_decision_carries_the_weakest_provenance_of_its_evidence) {
  Scenario scenario = surface(3);
  for (AlternateCandidate& candidate : scenario.set.candidates) {
    candidate.evidence.provenance = Provenance::real;
  }
  SelectionInput input = pfftest::make_input(scenario, 1);
  input.provenance = Provenance::real;
  PFF_CHECK(decide(input).provenance == Provenance::real);

  // One synthetic member is enough, wherever it stands in the set.
  for (std::size_t index = 0; index < scenario.set.candidates.size(); ++index) {
    Scenario mixed = scenario;
    mixed.set.candidates[index].evidence.provenance = Provenance::synthetic;
    SelectionInput mixed_input = pfftest::make_input(mixed, 1);
    mixed_input.provenance = Provenance::real;
    PFF_CHECK_MSG(decide(mixed_input).provenance == Provenance::synthetic, std::to_string(index));
  }
}

PFF_TEST(selector, a_runtime_opened_as_real_does_not_relabel_synthetic_evidence) {
  pfftest::TempDir dir("contract-provenance");
  FabricOptions options;
  options.directory = dir.path();
  options.provenance = Provenance::real;
  auto fabric = Fabric::open(options);
  PFF_REQUIRE(fabric.ok());
  AuthorityVector advance;
  advance.topology = Generation::from_value(1);
  advance.path_authority = Generation::from_value(1);
  PFF_REQUIRE(fabric.value()->set_authority(advance).ok());
  PFF_REQUIRE(fabric.value()->apply_policy(pfftest::make_policy(1)).ok());
  PFF_REQUIRE(fabric.value()->apply_obligations(pfftest::make_obligations(1)).ok());
  AlternateSet set;
  set.id = AlternateSetId::from_value(3);
  set.generation = Generation::from_value(1);
  set.completeness = SetCompleteness::complete;
  set.candidates.push_back(
      pfftest::make_candidate(PathId::from_value(50), 0, fabric.value()->authority()));
  PFF_REQUIRE(fabric.value()->apply_alternate_set(set).ok());
  auto decision =
      fabric.value()->evaluate(PathId::from_value(1), IncumbentCondition::failed, set.id);
  PFF_REQUIRE(decision.ok());
  PFF_CHECK(decision.value().selected == PathId::from_value(50));
  PFF_CHECK(decision.value().provenance == Provenance::synthetic);
}

PFF_TEST(selector, a_full_explanation_still_ends_with_the_refusal) {
  for (const std::size_t count : {std::size_t{3}, limits::max_explanation_steps - 1,
                                  limits::max_explanation_steps, std::size_t{200}}) {
    Scenario scenario = surface(count);
    for (AlternateCandidate& candidate : scenario.set.candidates) {
      candidate.evidence.health_ppm = 10;
    }
    const PromotionDecision decision = decide(scenario);
    const std::string text = std::to_string(count);
    PFF_CHECK_MSG(decision.outcome == PromotionOutcome::refused_proven_no_alternate, text);
    PFF_CHECK_MSG(decision.explanation.size() <= limits::max_explanation_steps, text);
    PFF_CHECK_MSG(!decision.explanation.empty() &&
                      decision.explanation.back().first == Reason::proven_no_alternate,
                  text);
    PFF_CHECK_MSG(!decision.explanation.empty() &&
                      decision.explanation.back().second == static_cast<std::int64_t>(count),
                  text);
  }
}

PFF_TEST(selector, mixed_evidence_gives_one_document_in_every_order) {
  Scenario scenario = surface(5);
  scenario.set.candidates[0].evidence.observed_under.policy = Generation::from_value(12);
  scenario.set.candidates[1].evidence.observed_under.boot = BootId::absent();
  scenario.set.candidates[2].evidence.provenance = Provenance::real;
  scenario.set.candidates[3].withdrawn = true;
  scenario.policy.allow_unknown_skip = true;
  const std::vector<std::byte> reference = canonical_bytes(decide(scenario));
  PFF_CHECK(!reference.empty());
  Rng rng(165);
  for (int round = 0; round < 60; ++round) {
    rng.shuffle(scenario.set.candidates);
    const PromotionDecision decision = decide(scenario);
    PFF_CHECK(decision.selected == PathId::from_value(102));
    PFF_CHECK(canonical_bytes(decision) == reference);
  }
}

PFF_TEST_MAIN()
