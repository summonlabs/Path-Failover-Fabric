// Promises of the coordinator service: every request that arrives is answered or
// ends its session, every refusal says why, and a stop releases everybody.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#endif

#include "framework.hpp"
#include "net.hpp"
#include "pff/fabric.hpp"
#include "pff/protocol.hpp"
#include "pff/server.hpp"
#include "support.hpp"
#include "tmpdir.hpp"

namespace {
// Allocations of at least this many bytes fail while it is not zero.
std::atomic<std::size_t> g_refused_size{0};
}  // namespace

// GCC sees through an inlined pair and calls free() on memory of operator new a mismatch.
#if defined(__GNUC__) && !defined(__clang__)
#define PFF_TEST_OUTLINE __attribute__((noinline))
#else
#define PFF_TEST_OUTLINE
#endif

PFF_TEST_OUTLINE void* operator new(std::size_t size) {
  const std::size_t refused = g_refused_size.load();
  void* memory = refused != 0 && size >= refused ? nullptr : std::malloc(size == 0 ? 1 : size);
  if (memory == nullptr) {
    throw std::bad_alloc();
  }
  return memory;
}
PFF_TEST_OUTLINE void operator delete(void* memory) noexcept { std::free(memory); }
PFF_TEST_OUTLINE void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

using namespace pff;
using pfftest::TempDir;

namespace {

std::span<const std::byte> view(const std::vector<std::byte>& bytes) {
  return std::span<const std::byte>(bytes.data(), bytes.size());
}

void append(std::vector<std::byte>& out, const std::vector<std::byte>& bytes) {
  out.insert(out.end(), bytes.begin(), bytes.end());
}

// A coordinator with its accept loop, stopped and joined at the end of the case.
class Service {
 public:
  explicit Service(const std::string& label) : Service(label, ServerOptions()) {}
  Service(const std::string& label, const ServerOptions& options) : dir_(label) {
    FabricOptions fabric_options;
    fabric_options.directory = dir_.path();
    auto fabric = Fabric::open(fabric_options);
    if (!fabric.ok()) {
      return;
    }
    fabric_ = std::move(fabric).value();
    auto server = Server::start(options, *fabric_);
    if (!server.ok()) {
      return;
    }
    server_ = std::move(server).value();
    thread_ = std::thread([this] { result_ = server_->run(); });
  }
  ~Service() { stop(); }
  Service(const Service&) = delete;
  Service& operator=(const Service&) = delete;

  void stop() {
    if (server_ != nullptr) {
      server_->request_stop();
    }
    join();
  }
  void join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  [[nodiscard]] bool ready() const { return server_ != nullptr; }
  [[nodiscard]] Fabric& fabric() { return *fabric_; }
  [[nodiscard]] Server& server() { return *server_; }
  [[nodiscard]] const Status& result() const { return result_; }

 private:
  TempDir dir_;
  std::unique_ptr<Fabric> fabric_;
  std::unique_ptr<Server> server_;
  Status result_;
  std::thread thread_;
};

std::vector<std::byte> hello_frame() {
  HelloRequest hello;
  hello.client = "contract";
  return encode_frame(MsgType::hello, 1, 0, view(encode_hello_request(hello)));
}

// A connection without a client behind it: it sends exactly what it is told.
class Raw {
 public:
  explicit Raw(std::uint16_t port) {
    auto handle = net::connect_loopback("127.0.0.1", port);
    if (handle.ok()) {
      handle_ = handle.value();
    }
  }
  ~Raw() { static_cast<void>(net::close_handle(handle_)); }
  Raw(const Raw&) = delete;
  Raw& operator=(const Raw&) = delete;

  [[nodiscard]] bool connected() const { return handle_ != net::invalid_handle; }
  bool send(const std::vector<std::byte>& bytes) { return net::send_all(handle_, view(bytes)).ok(); }
  Result<Frame> receive() {
    std::vector<std::byte> buffer(4096);
    while (true) {
      auto frame = decoder_.pop();
      if (frame.ok() || decoder_.failed()) {
        return frame;
      }
      auto got = net::recv_some(handle_, std::span<std::byte>(buffer.data(), buffer.size()));
      if (!got.ok() || got.value() == 0) {
        return Status(Code::io_failure, Reason::io_failure, "connection closed");
      }
      static_cast<void>(
          decoder_.feed(std::span<const std::byte>(buffer.data(), got.value())));
    }
  }
  bool handshake() {
    if (!send(hello_frame())) {
      return false;
    }
    auto answer = receive();
    if (!answer.ok() || answer.value().type != MsgType::hello_ack) {
      return false;
    }
    auto hello = decode_hello_response(view(answer.value().payload));
    if (!hello.ok()) {
      return false;
    }
    header_.session = hello.value().session;
    header_.epoch = hello.value().epoch;
    header_.boot = hello.value().boot;
    return true;
  }
  // The next request of this session, followed by the given body.
  std::vector<std::byte> request(MsgType type, std::uint64_t frame_sequence,
                                 const std::vector<std::byte>& body) {
    ++header_.request_sequence;
    return encode_frame(type, frame_sequence, 0, view(encode_session_request(header_, view(body))));
  }

 private:
  net::handle_t handle_ = net::invalid_handle;
  FrameDecoder decoder_;
  SessionHeader header_;
};

// The reason of an error answer; Reason::none for every other frame.
Reason refusal(const Result<Frame>& answer) {
  if (!answer.ok() || answer.value().type != MsgType::error_rsp) {
    return Reason::none;
  }
  auto error = decode_error_response(view(answer.value().payload));
  return error.ok() ? error.value().reason : Reason::none;
}

constexpr std::uint64_t kSet = 21;

// Policy, obligations and a set of three candidates, all under current authority.
bool configure(Fabric& fabric) {
  AuthorityVector advance;
  advance.topology = Generation::from_value(1);
  advance.path_authority = Generation::from_value(1);
  if (!fabric.set_authority(advance).ok() || !fabric.apply_policy(pfftest::make_policy(1)).ok() ||
      !fabric.apply_policy(pfftest::make_policy(2)).ok() ||
      !fabric.apply_obligations(pfftest::make_obligations(1)).ok()) {
    return false;
  }
  AlternateSet set;
  set.id = AlternateSetId::from_value(kSet);
  set.generation = Generation::from_value(1);
  set.completeness = SetCompleteness::complete;
  for (std::uint32_t index = 0; index < 3; ++index) {
    set.candidates.push_back(pfftest::make_candidate(PathId::from_value(500 + index), index,
                                                     fabric.authority()));
  }
  return fabric.apply_alternate_set(set).ok();
}

PromotionRequest request_under(const AuthorityVector& authority) {
  PromotionRequest request;
  request.incumbent = PathId::from_value(1);
  request.set = AlternateSetId::from_value(kSet);
  request.set_generation = Generation::from_value(1);
  request.policy_generation = authority.policy;
  request.obligations_generation = authority.obligations;
  request.topology_generation = authority.topology;
  request.path_authority_generation = authority.path_authority;
  request.epoch = authority.epoch;
  request.boot = authority.boot;
  return request;
}

Result<std::unique_ptr<Client>> connect(std::uint16_t port) {
  ClientOptions options;
  options.port = port;
  return Client::connect(options);
}

}  // namespace

PFF_TEST(server, requests_sent_right_behind_the_handshake_are_answered) {
  Service service("behind-hello");
  PFF_REQUIRE(service.ready());
  Raw raw(service.server().port());
  PFF_REQUIRE(raw.connected());
  SessionHeader header;
  header.session = SessionId::from_value(1);
  header.epoch = service.fabric().identity().epoch;
  header.boot = service.fabric().identity().boot;
  header.request_sequence = 1;
  std::vector<std::byte> bytes = hello_frame();
  append(bytes, encode_frame(MsgType::status_req, 2, 0, view(encode_session_request(header, {}))));
  PFF_REQUIRE(raw.send(bytes));
  auto greeting = raw.receive();
  PFF_CHECK(greeting.ok() && greeting.value().type == MsgType::hello_ack);
  auto answer = raw.receive();
  PFF_CHECK(answer.ok() && answer.value().type == MsgType::status_rsp);
}

PFF_TEST(server, a_damaged_frame_ends_the_session) {
  Service service("damaged");
  PFF_REQUIRE(service.ready());
  Raw raw(service.server().port());
  PFF_REQUIRE(raw.connected() && raw.handshake());
  std::vector<std::byte> frame = raw.request(MsgType::status_req, 2, {});
  frame.back() ^= std::byte{0x01};
  PFF_REQUIRE(raw.send(frame));
  PFF_CHECK(!raw.receive().ok());
}

PFF_TEST(server, large_requests_sent_back_to_back_are_all_answered) {
  Service service("large");
  PFF_REQUIRE(service.ready());
  Raw raw(service.server().port());
  PFF_REQUIRE(raw.connected() && raw.handshake());
  // Frames of the largest size: the read that completes one brings the next along.
  constexpr std::size_t kSessionHeader = 32;
  const std::vector<std::byte> body(limits::max_frame_payload - kSessionHeader, std::byte{0xFF});
  std::vector<std::byte> bytes;
  for (std::uint64_t sequence = 2; sequence < 5; ++sequence) {
    append(bytes, raw.request(MsgType::set_policy_req, sequence, body));
  }
  PFF_REQUIRE(raw.send(bytes));
  for (std::uint64_t sequence = 2; sequence < 5; ++sequence) {
    auto answer = raw.receive();
    PFF_CHECK(answer.ok() && answer.value().sequence == sequence);
    PFF_CHECK_EQ(refusal(answer), Reason::invalid_payload);
  }
}

PFF_TEST(server, a_client_over_the_session_bound_is_told_so) {
  ServerOptions options;
  options.max_sessions = 1;
  Service service("bound", options);
  PFF_REQUIRE(service.ready());
  auto first = connect(service.server().port());
  PFF_REQUIRE(first.ok());
  for (int round = 0; round < 40; ++round) {
    auto second = connect(service.server().port());
    PFF_REQUIRE(!second.ok());
    PFF_CHECK_EQ(second.status().code, Code::exhausted);
    PFF_CHECK_EQ(second.status().reason, Reason::session_limit);
  }
  // Also a client that has not greeted yet.
  Raw silent(service.server().port());
  PFF_REQUIRE(silent.connected());
  PFF_CHECK_EQ(refusal(silent.receive()), Reason::session_limit);
  PFF_CHECK(!silent.receive().ok());
  PFF_CHECK(first.value()->status().ok());
}

PFF_TEST(server, a_stop_releases_a_client_that_never_reads) {
  Service service("never-reads");
  PFF_REQUIRE(service.ready());
  Raw raw(service.server().port());
  PFF_REQUIRE(raw.connected() && raw.handshake());
  std::thread writer([&raw] {
    for (std::uint64_t sequence = 2; raw.send(raw.request(MsgType::status_req, sequence, {}));
         ++sequence) {
    }
  });
  // The service is stuck in its answer once it handles nothing more.
  std::uint64_t handled = 0;
  for (int same = 0; same < 40;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const std::uint64_t now = service.server().stats().requests_handled;
    same = now == handled ? same + 1 : 0;
    handled = now;
  }
  PFF_CHECK(handled > 0);
  service.stop();
  writer.join();
  PFF_CHECK(service.result().ok());
}

PFF_TEST(server, a_stop_releases_a_silent_client) {
  Service service("silent");
  PFF_REQUIRE(service.ready());
  Raw greeted(service.server().port());
  PFF_REQUIRE(greeted.connected() && greeted.handshake());
  Raw silent(service.server().port());
  PFF_REQUIRE(silent.connected());
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  service.stop();
  PFF_CHECK(service.result().ok());
  PFF_CHECK(!greeted.receive().ok());
}

PFF_TEST(server, a_request_under_other_generations_gets_no_grant) {
  Service service("generations");
  PFF_REQUIRE(service.ready() && configure(service.fabric()));
  auto client = connect(service.server().port());
  PFF_REQUIRE(client.ok());
  const AuthorityVector current = client.value()->hello().authority;
  std::vector<PromotionRequest> requests(4, request_under(current));
  requests[0].policy_generation = Generation::from_value(1);
  requests[1].topology_generation = Generation::from_value(current.topology.value() + 1);
  requests[2].boot = BootId::from_value(current.boot.value() + 1);
  requests[3].set_generation = Generation::from_value(2);
  for (std::size_t index = 0; index < requests.size(); ++index) {
    const PromotionOutcome expected = index % 2 == 0 ? PromotionOutcome::refused_stale_authority
                                                     : PromotionOutcome::refused_conflict;
    auto advice = client.value()->evaluate(requests[index]);
    PFF_REQUIRE(advice.ok());
    PFF_CHECK_EQ(advice.value().outcome, expected);
    auto promotion = client.value()->promote(requests[index]);
    PFF_REQUIRE(promotion.ok());
    PFF_CHECK_EQ(promotion.value().decision.outcome, expected);
    PFF_CHECK(!promotion.value().grant.valid());
    PFF_CHECK_EQ(service.fabric().active_attempt_count(), std::size_t{0});
  }
  auto granted = client.value()->promote(request_under(current));
  PFF_REQUIRE(granted.ok());
  PFF_CHECK_EQ(granted.value().decision.outcome, PromotionOutcome::authorized);
  PFF_CHECK(granted.value().grant.valid());
}

PFF_TEST(server, trailing_bytes_never_stop_the_service) {
  Service service("trailing");
  PFF_REQUIRE(service.ready());
  Raw raw(service.server().port());
  PFF_REQUIRE(raw.connected() && raw.handshake());
  const std::vector<std::byte> extra(1, std::byte{0x00});
  PFF_REQUIRE(raw.send(raw.request(MsgType::status_req, 2, extra)));
  PFF_CHECK_EQ(refusal(raw.receive()), Reason::invalid_payload);
  PFF_REQUIRE(raw.send(raw.request(MsgType::shutdown_req, 3, extra)));
  PFF_CHECK_EQ(refusal(raw.receive()), Reason::invalid_payload);
  PFF_CHECK(!service.server().stopped());
}

PFF_TEST(server, a_replayed_frame_sequence_is_refused) {
  Service service("frame-sequence");
  PFF_REQUIRE(service.ready());
  Raw raw(service.server().port());
  PFF_REQUIRE(raw.connected() && raw.handshake());
  PFF_REQUIRE(raw.send(raw.request(MsgType::status_req, 7, {})));
  auto accepted = raw.receive();
  PFF_CHECK(accepted.ok() && accepted.value().type == MsgType::status_rsp);
  PFF_REQUIRE(raw.send(raw.request(MsgType::status_req, 7, {})));
  PFF_CHECK_EQ(refusal(raw.receive()), Reason::sequence_regression);
  PFF_CHECK(!raw.receive().ok());
}

PFF_TEST(server, a_refused_handshake_is_answered_and_counted) {
  Service service("handshake");
  PFF_REQUIRE(service.ready());
  {
    Raw raw(service.server().port());
    PFF_REQUIRE(raw.connected());
    PFF_REQUIRE(raw.send(encode_frame(MsgType::hello, 1, 0, {})));
    PFF_CHECK_EQ(refusal(raw.receive()), Reason::invalid_payload);
    PFF_CHECK_EQ(service.server().stats().frames_rejected, std::uint64_t{1});
  }
  {
    Raw raw(service.server().port());
    PFF_REQUIRE(raw.connected() && raw.handshake());
    PFF_REQUIRE(raw.send(raw.request(MsgType::status_rsp, 2, {})));
    PFF_CHECK_EQ(refusal(raw.receive()), Reason::message_unsupported);
    PFF_CHECK_EQ(service.server().stats().frames_rejected, std::uint64_t{2});
  }
}

PFF_TEST(server, lineage_is_truncated_only_when_entries_are_missing) {
  Service service("lineage");
  PFF_REQUIRE(service.ready() && configure(service.fabric()));
  for (int round = 0; round < 2; ++round) {
    auto promotion = service.fabric().begin_promotion(
        PathId::from_value(1), IncumbentCondition::failed, AlternateSetId::from_value(kSet));
    PFF_REQUIRE(promotion.ok() && promotion.value().authorized());
    PFF_REQUIRE(service.fabric()
                    .abandon_attempt(promotion.value().grant.attempt, Reason::attempt_superseded)
                    .ok());
  }
  const std::vector<LineageEntry> all = service.fabric().lineage(limits::max_lineage);
  PFF_REQUIRE(all.size() >= 2);
  auto client = connect(service.server().port());
  PFF_REQUIRE(client.ok());
  auto complete = client.value()->lineage(all.size());
  PFF_REQUIRE(complete.ok());
  PFF_CHECK_EQ(complete.value().entries.size(), all.size());
  PFF_CHECK(!complete.value().truncated);
  auto cut = client.value()->lineage(all.size() - 1);
  PFF_REQUIRE(cut.ok() && cut.value().entries.size() == all.size() - 1);
  PFF_CHECK(cut.value().truncated);
  PFF_CHECK_EQ(cut.value().entries.back().sequence, all.back().sequence);
}

PFF_TEST(server, the_bind_address_is_used_or_refused) {
  ServerOptions options;
  options.bind_address = "127.0.0.2";
  Service service("bind", options);
  PFF_REQUIRE(service.ready());
  ClientOptions client_options;
  client_options.host = "127.0.0.2";
  client_options.port = service.server().port();
  PFF_CHECK(Client::connect(client_options).ok());
  for (const char* address : {"0.0.0.0", "192.0.2.7", "localhost", ""}) {
    options.bind_address = address;
    auto refused = Server::start(options, service.fabric());
    PFF_CHECK_MSG(!refused.ok(), address);
    PFF_CHECK_EQ(refused.status().reason, Reason::domain_invalid);
  }
}

PFF_TEST(server, a_service_that_never_ran_leaves_no_listener) {
  TempDir dir("never-ran");
  FabricOptions options;
  options.directory = dir.path();
  auto fabric = Fabric::open(options);
  PFF_REQUIRE(fabric.ok());
  std::uint16_t port = 0;
  {
    auto server = Server::start(ServerOptions(), *fabric.value());
    PFF_REQUIRE(server.ok());
    port = server.value()->port();
  }
  Raw raw(port);
  PFF_CHECK(!raw.connected());
}

PFF_TEST(server, an_allocation_failure_ends_only_its_session) {
  Service service("allocation");
  PFF_REQUIRE(service.ready());
  {
    Raw raw(service.server().port());
    PFF_REQUIRE(raw.connected() && raw.handshake());
    const std::vector<std::byte> body(limits::max_frame_payload - 64, std::byte{0xFF});
    const std::vector<std::byte> frame = raw.request(MsgType::set_policy_req, 2, body);
    g_refused_size.store(std::size_t{512} * 1024);
    static_cast<void>(raw.send(frame));
    PFF_CHECK(!raw.receive().ok());
    g_refused_size.store(0);
  }
  auto client = connect(service.server().port());
  PFF_REQUIRE(client.ok());
  PFF_CHECK(client.value()->status().ok());
}

#ifdef _WIN32
PFF_TEST(server, no_session_outlives_a_run_that_failed) {
  Service service("broken-listener");
  PFF_REQUIRE(service.ready());
  auto client = connect(service.server().port());
  PFF_REQUIRE(client.ok());
  // Take the listening socket away from the service, so that its accept fails.
  bool taken = false;
  for (std::uintptr_t value = 4; value < 0x10000 && !taken; value += 4) {
    const SOCKET candidate = static_cast<SOCKET>(value);
    int listening = 0;
    int length = static_cast<int>(sizeof(listening));
    sockaddr_in address = {};
    int address_length = static_cast<int>(sizeof(address));
    taken = ::getsockopt(candidate, SOL_SOCKET, SO_ACCEPTCONN, reinterpret_cast<char*>(&listening),
                         &length) == 0 &&
            listening != 0 &&
            ::getsockname(candidate, reinterpret_cast<sockaddr*>(&address), &address_length) == 0 &&
            ntohs(address.sin_port) == service.server().port() && ::closesocket(candidate) == 0;
  }
  PFF_REQUIRE(taken);
  service.join();
  PFF_CHECK(!service.result().ok());
  PFF_CHECK_EQ(service.server().stats().active_sessions, std::uint64_t{0});
  PFF_CHECK(!client.value()->status().ok());
}
#endif

PFF_TEST_MAIN()
