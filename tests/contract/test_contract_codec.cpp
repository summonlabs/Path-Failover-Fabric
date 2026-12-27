// Contract cases of the framed protocol.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <cstddef>
#include <span>
#include <vector>

#include "framework.hpp"
#include "pff/protocol.hpp"

using namespace pff;

PFF_TEST(contract_codec, a_frame_behind_a_large_one_is_not_refused) {
  const std::vector<std::byte> large(limits::max_frame_payload, std::byte{0x5A});
  const std::vector<std::byte> first = encode_frame(MsgType::ok_rsp, 1, 0, large);
  const std::vector<std::byte> second = encode_frame(MsgType::ok_rsp, 2, 0, {});
  PFF_REQUIRE(first.size() == limits::max_frame_bytes);
  PFF_REQUIRE(!second.empty());
  std::vector<std::byte> stream = first;
  stream.insert(stream.end(), second.begin(), second.end());
  // Both frames are legal; only the place where the stream is cut differs.
  const std::span<const std::byte> all(stream);
  FrameDecoder decoder;
  PFF_CHECK(decoder.feed(all.first(first.size() - 10)).ok());
  PFF_CHECK(decoder.feed(all.subspan(first.size() - 10)).ok());
  const auto one = decoder.pop();
  const auto two = decoder.pop();
  PFF_REQUIRE(one.ok());
  PFF_REQUIRE(two.ok());
  PFF_CHECK_EQ(one.value().sequence, std::uint64_t{1});
  PFF_CHECK_EQ(two.value().sequence, std::uint64_t{2});
}

PFF_TEST_MAIN()
