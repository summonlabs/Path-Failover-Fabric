// Promises of the client: a session whose exchange broke down is over, and a
// refusal is never reported as an accepted request.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "framework.hpp"
#include "net.hpp"
#include "pff/protocol.hpp"
#include "pff/server.hpp"

using namespace pff;

namespace {

std::span<const std::byte> view(const std::vector<std::byte>& bytes) {
  return std::span<const std::byte>(bytes.data(), bytes.size());
}

// A coordinator that greets one client and then answers as the case says. It
// remembers every request that reached it.
class Coordinator {
 public:
  using Answer = std::function<std::vector<std::byte>(const Frame& request)>;

  explicit Coordinator(Answer answer) : answer_(std::move(answer)) {
    auto listener = net::initialize() ? net::listen_loopback(0, port_)
                                      : Result<net::handle_t>(Status(Code::unsupported, Reason::io_failure));
    if (listener.ok()) {
      listener_ = listener.value();
      thread_ = std::thread([this] { serve(); });
    }
  }
  ~Coordinator() {
    static_cast<void>(finish());
    static_cast<void>(net::close_handle(listener_));
  }
  Coordinator(const Coordinator&) = delete;
  Coordinator& operator=(const Coordinator&) = delete;

  Result<std::unique_ptr<Client>> connect() const {
    ClientOptions options;
    options.port = port_;
    return Client::connect(options);
  }
  // The number of requests that arrived. The client has to be gone before.
  std::size_t finish() {
    if (thread_.joinable()) {
      thread_.join();
    }
    return requests_;
  }

 private:
  void serve() {
    auto accepted = net::accept_one(listener_);
    if (!accepted.ok()) {
      return;
    }
    const net::handle_t handle = accepted.value();
    FrameDecoder decoder;
    std::vector<std::byte> buffer(4096);
    while (true) {
      auto got = net::recv_some(handle, std::span<std::byte>(buffer.data(), buffer.size()));
      if (!got.ok() || got.value() == 0) {
        break;
      }
      static_cast<void>(decoder.feed(std::span<const std::byte>(buffer.data(), got.value())));
      for (auto frame = decoder.pop(); frame.ok(); frame = decoder.pop()) {
        std::vector<std::byte> bytes;
        if (frame.value().type == MsgType::hello) {
          HelloResponse hello;
          hello.session = SessionId::from_value(1);
          hello.epoch = Epoch::from_value(1);
          hello.boot = BootId::from_value(1);
          hello.max_requests_per_session = 100;
          bytes = encode_frame(MsgType::hello_ack, frame.value().sequence, 0,
                               view(encode_hello_response(hello)));
        } else {
          ++requests_;
          bytes = answer_(frame.value());
        }
        static_cast<void>(net::send_all(handle, view(bytes)));
      }
    }
    static_cast<void>(net::close_handle(handle));
  }

  Answer answer_;
  net::handle_t listener_ = net::invalid_handle;
  std::uint16_t port_ = 0;
  std::size_t requests_ = 0;
  std::thread thread_;
};

// Two fences over one session whose first answer is the given one. Returns how
// many of them reached the coordinator.
std::size_t requests_after(const Coordinator::Answer& answer) {
  Coordinator coordinator(answer);
  auto client = coordinator.connect();
  PFF_CHECK(client.ok());
  if (!client.ok()) {
    return 0;
  }
  PFF_CHECK(!client.value()->fence_path(PathId::from_value(1), Reason::path_fenced).ok());
  PFF_CHECK(!client.value()->fence_path(PathId::from_value(2), Reason::path_fenced).ok());
  std::unique_ptr<Client> gone = std::move(client).value();
  gone.reset();
  return coordinator.finish();
}

}  // namespace

PFF_TEST(client, nothing_is_requested_after_a_damaged_answer) {
  PFF_CHECK_EQ(requests_after([](const Frame& request) {
                 std::vector<std::byte> bytes =
                     encode_frame(MsgType::ok_rsp, request.sequence, 0, {});
                 bytes.back() ^= std::byte{0x01};
                 return bytes;
               }),
               std::size_t{1});
}

PFF_TEST(client, nothing_is_requested_after_an_answer_to_another_request) {
  PFF_CHECK_EQ(requests_after([](const Frame& request) {
                 return encode_frame(MsgType::ok_rsp, request.sequence - 1, 0, {});
               }),
               std::size_t{1});
}

PFF_TEST(client, an_error_answer_is_never_a_success) {
  Coordinator coordinator([](const Frame& request) {
    return encode_frame(MsgType::error_rsp, request.sequence, 0,
                        view(encode_error_response(ErrorResponse{Code::ok, Reason::none, ""})));
  });
  auto client = coordinator.connect();
  PFF_REQUIRE(client.ok());
  PFF_CHECK(!client.value()->fence_path(PathId::from_value(1), Reason::path_fenced).ok());
  std::unique_ptr<Client> gone = std::move(client).value();
  gone.reset();
}

PFF_TEST(client, an_accepted_request_keeps_the_session) {
  Coordinator coordinator([](const Frame& request) {
    return encode_frame(MsgType::ok_rsp, request.sequence, 0, {});
  });
  auto client = coordinator.connect();
  PFF_REQUIRE(client.ok());
  PFF_CHECK(client.value()->fence_path(PathId::from_value(1), Reason::path_fenced).ok());
  PFF_CHECK(client.value()->fence_path(PathId::from_value(2), Reason::path_fenced).ok());
  std::unique_ptr<Client> gone = std::move(client).value();
  gone.reset();
  PFF_CHECK_EQ(coordinator.finish(), std::size_t{2});
}

PFF_TEST_MAIN()
