// Copyright 2026 gRPC authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_TRANSPORT_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_TRANSPORT_H

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/memory_allocator.h>
#include <grpc/support/port_platform.h>

#include <cstdint>
#include <memory>

#include "src/core/call/call_destination.h"
#include "src/core/call/call_spine.h"
#include "src/core/channelz/channelz.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/util/ref_counted_ptr.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace h2rust {

// Reads GRPC_H2RUST_MODE ("both" [default], "client", "server", or "off").
bool ShouldEnableClient();
bool ShouldEnableServer();

class H2RustCore;

class H2RustClientTransport final : public ClientTransport {
 public:
  H2RustClientTransport(
      std::unique_ptr<grpc_event_engine::experimental::EventEngine::Endpoint>
          endpoint,
      SliceBuffer already_received, const ChannelArgs& channel_args,
      std::shared_ptr<grpc_event_engine::experimental::EventEngine>
          event_engine,
      absl::AnyInvocable<void(absl::StatusOr<uint32_t>)> on_receive_settings);
  ~H2RustClientTransport() override;

  void SpawnTransportLoops();

  void StartCall(CallHandler call_handler) override;

  FilterStackTransport* filter_stack_transport() override { return nullptr; }
  ClientTransport* client_transport() override { return this; }
  ServerTransport* server_transport() override { return nullptr; }

  absl::string_view GetTransportName() const override { return "http2"; }
  void SetPollset(grpc_stream*, grpc_pollset*) override {}
  void SetPollsetSet(grpc_stream*, grpc_pollset_set*) override {}
  void PerformOp(grpc_transport_op* op) override;
  void StartWatch(RefCountedPtr<StateWatcher> watcher) override;
  void StopWatch(RefCountedPtr<StateWatcher> watcher) override;
  RefCountedPtr<channelz::SocketNode> GetSocketNode() const override;
  void Orphan() override;

 private:
  RefCountedPtr<H2RustCore> core_;
};

class H2RustServerTransport final : public ServerTransport {
 public:
  H2RustServerTransport(
      std::unique_ptr<grpc_event_engine::experimental::EventEngine::Endpoint>
          endpoint,
      SliceBuffer already_received, const ChannelArgs& channel_args,
      std::shared_ptr<grpc_event_engine::experimental::EventEngine>
          event_engine,
      absl::AnyInvocable<void(absl::StatusOr<uint32_t>)> on_receive_settings,
      absl::AnyInvocable<void()> on_close_callback,
      grpc_event_engine::experimental::MemoryAllocator server_allocator = {});
  ~H2RustServerTransport() override;

  void SetCallDestination(
      RefCountedPtr<UnstartedCallDestination> unstarted_call_handler) override;

  FilterStackTransport* filter_stack_transport() override { return nullptr; }
  ClientTransport* client_transport() override { return nullptr; }
  ServerTransport* server_transport() override { return this; }

  absl::string_view GetTransportName() const override { return "http2"; }
  void SetPollset(grpc_stream*, grpc_pollset*) override {}
  void SetPollsetSet(grpc_stream*, grpc_pollset_set*) override {}
  void PerformOp(grpc_transport_op* op) override;
  void StartWatch(RefCountedPtr<StateWatcher> watcher) override;
  void StopWatch(RefCountedPtr<StateWatcher> watcher) override;
  RefCountedPtr<channelz::SocketNode> GetSocketNode() const override;
  void Orphan() override;

 private:
  RefCountedPtr<H2RustCore> core_;
};

}  // namespace h2rust
}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_TRANSPORT_H
