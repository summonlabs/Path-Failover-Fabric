// Contract suite: what the model accepts can be used, stored and read back.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <cstdint>
#include <string>

#include "framework.hpp"
#include "pff/canonical.hpp"
#include "pff/fabric.hpp"
#include "pff/model.hpp"
#include "pff/wire.hpp"
#include "support.hpp"
#include "tmpdir.hpp"

using namespace pff;

namespace {

PathEvidence good_evidence() {
  return pfftest::make_candidate(PathId::from_value(9), 0,
                                 pfftest::make_authority(1, 1, 1, 1, 1, 1))
      .evidence;
}

bool reads_back(const PathEvidence& evidence) {
  ByteWriter writer(256, limits::max_record_payload);
  wire::put(writer, evidence);
  if (!writer.ok()) {
    return false;
  }
  ByteReader reader(writer.data());
  return wire::get_evidence(reader).ok() && reader.at_end();
}

bool reads_back(const EffectEvidence& effect) {
  ByteWriter writer(256, limits::max_record_payload);
  wire::put(writer, effect);
  if (!writer.ok()) {
    return false;
  }
  ByteReader reader(writer.data());
  return wire::get_effect(reader).ok() && reader.at_end();
}

bool reads_back(const AlternateSet& set) {
  ByteWriter writer(256, limits::max_record_payload);
  wire::put(writer, set);
  if (!writer.ok()) {
    return false;
  }
  ByteReader reader(writer.data());
  return wire::get_set(reader).ok() && reader.at_end();
}

}  // namespace

PFF_TEST(model, evidence_that_validates_can_be_read_back) {
  for (unsigned raw = 0; raw < 256; ++raw) {
    const auto value = static_cast<std::uint8_t>(raw);
    PathEvidence fields[5] = {good_evidence(), good_evidence(), good_evidence(), good_evidence(),
                              good_evidence()};
    fields[0].freshness = static_cast<Freshness>(value);
    fields[1].eligibility = static_cast<Eligibility>(value);
    fields[2].reachability = static_cast<Reachability>(value);
    fields[3].capacity = static_cast<CapacityClass>(value);
    fields[4].provenance = static_cast<Provenance>(value);
    for (const PathEvidence& evidence : fields) {
      PFF_CHECK_MSG(evidence.validate().ok() == reads_back(evidence), std::to_string(raw));
    }
  }
}

PFF_TEST(model, an_effect_that_validates_can_be_read_back) {
  for (unsigned raw = 0; raw < 256; ++raw) {
    EffectEvidence effect;
    effect.id = EvidenceId::from_value(1);
    effect.path = PathId::from_value(2);
    effect.effect_verified = true;
    effect.provenance = static_cast<Provenance>(static_cast<std::uint8_t>(raw));
    PFF_CHECK_MSG(effect.validate().ok() == reads_back(effect), std::to_string(raw));
  }
}

PFF_TEST(model, a_set_that_validates_can_be_read_back) {
  for (unsigned raw = 0; raw < 256; ++raw) {
    AlternateSet set;
    set.id = AlternateSetId::from_value(1);
    set.generation = Generation::from_value(1);
    set.completeness = static_cast<SetCompleteness>(static_cast<std::uint8_t>(raw));
    set.candidates.push_back(pfftest::make_candidate(PathId::from_value(9), 0,
                                                     pfftest::make_authority(1, 1, 1, 1, 1, 1)));
    PFF_CHECK_MSG(set.validate().ok() == reads_back(set), std::to_string(raw));
  }
}

PFF_TEST(model, an_undefined_state_never_makes_the_directory_unreadable) {
  pfftest::TempDir dir("contract-undefined-state");
  FabricOptions options;
  options.directory = dir.path();
  AlternateSet set;
  set.id = AlternateSetId::from_value(3);
  set.generation = Generation::from_value(1);
  set.completeness = SetCompleteness::complete;
  {
    auto fabric = Fabric::open(options);
    PFF_REQUIRE(fabric.ok());
    set.candidates.push_back(
        pfftest::make_candidate(PathId::from_value(50), 0, fabric.value()->authority()));
    set.candidates[0].evidence.capacity = static_cast<CapacityClass>(9);
    const Status refused = fabric.value()->apply_alternate_set(set);
    PFF_CHECK(!refused.ok());
    set.candidates[0].evidence.capacity = CapacityClass::sufficient;
    PFF_CHECK(fabric.value()->apply_alternate_set(set).ok());
  }
  auto reopened = Fabric::open(options);
  PFF_REQUIRE(reopened.ok());
  PFF_CHECK_EQ(reopened.value()->alternate_set_count(), std::size_t{1});
}

PFF_TEST_MAIN()
