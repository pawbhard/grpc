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

#include "src/core/ext/transport/h2rust/compat/h2rust_core.h"
#include "src/core/transport/message_size_service_config.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace h2rust {

GPR_ATTRIBUTE_NOINLINE uint32_t
H2RustCore::EffectiveMaxRecvMsgLenFromSvcCfgCold(
    const ServiceConfigCallData* svc_cfg) const {
  if (const auto* cfg = static_cast<const MessageSizeParsedConfig*>(
          svc_cfg->GetMethodParsedConfig(message_size_parser_index_));
      GPR_UNLIKELY(cfg != nullptr && cfg->max_recv_size().has_value())) {
    return std::min(max_recv_msg_len_, *cfg->max_recv_size());
  }
  return max_recv_msg_len_;
}

H2RUST_COLD_NOINLINE void H2RustCore::MaybeQueueTcpCallTracer(Arena* arena) {
  CallTracer* ct = arena->GetContext<CallTracer>();
  if (ct == nullptr) return;
  auto tcp_tracer = ct->StartNewTcpTrace();
  if (tcp_tracer == nullptr) return;
  MutexLock lock(mu_);
  pending_tcp_call_tracers_.push_back({std::move(tcp_tracer), 0});
  has_pending_tcp_tracers_.store(true, std::memory_order_release);
}

H2RUST_COLD_NOINLINE void H2RustCore::MaybeQueueTcpCallTracerLocked(
    Arena* arena) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  CallTracer* ct = arena->GetContext<CallTracer>();
  if (ct == nullptr) return;
  auto tcp_tracer = ct->StartNewTcpTrace();
  if (tcp_tracer == nullptr) return;
  pending_tcp_call_tracers_.push_back({std::move(tcp_tracer), 0});
  has_pending_tcp_tracers_.store(true, std::memory_order_release);
}

H2RUST_COLD_NOINLINE void H2RustCore::AttachWriteEventSink(
    EventEngine::Endpoint* ep, EventEngine::Endpoint::WriteArgs& wargs,
    bool trace_ztrace) {
  std::vector<PendingTcpTracer> tcp_tracers;
  if (has_pending_tcp_tracers_.load(std::memory_order_acquire)) {
    MutexLock lock(mu_);
    tcp_tracers.swap(pending_tcp_call_tracers_);
    has_pending_tcp_tracers_.store(false, std::memory_order_release);
  }
  if (tcp_tracers.empty() && !trace_ztrace) return;
  auto telemetry_info = ep->GetTelemetryInfo();
  if (telemetry_info == nullptr) return;
  auto metrics_set = telemetry_info->GetFullMetricsSet();
  using WriteEvent = EventEngine::Endpoint::WriteEvent;
  using WriteMetric = EventEngine::Endpoint::WriteMetric;
  using WriteEventSink = EventEngine::Endpoint::WriteEventSink;
  wargs.set_metrics_sink(WriteEventSink(
      std::move(metrics_set),
      {WriteEvent::kSendMsg, WriteEvent::kScheduled, WriteEvent::kSent,
       WriteEvent::kAcked, WriteEvent::kClosed},
      [self = Ref(), tcp_tracers = std::move(tcp_tracers),
       telemetry_info = std::move(telemetry_info),
       trace_ztrace](WriteEvent event, absl::Time timestamp,
                     std::vector<WriteMetric> metrics) {
        if (!tcp_tracers.empty()) {
          std::vector<TcpCallTracer::TcpEventMetric> tcp_metrics;
          tcp_metrics.reserve(metrics.size());
          for (const auto& metric : metrics) {
            if (auto name = telemetry_info->GetMetricName(metric.key);
                name.has_value()) {
              tcp_metrics.push_back(
                  TcpCallTracer::TcpEventMetric{*name, metric.value});
            }
          }
          for (const auto& entry : tcp_tracers) {
            entry.tracer->RecordEvent(event, timestamp, entry.byte_offset,
                                      tcp_metrics);
          }
        }
        if (trace_ztrace) {
          self->ztrace_collector_.Append([&]() {
            return H2TcpMetricsTrace{telemetry_info, event, std::move(metrics),
                                     timestamp};
          });
        }
      }));
}

}  // namespace h2rust
}  // namespace grpc_core
