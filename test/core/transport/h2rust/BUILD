# Copyright 2026 gRPC authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

load("//bazel:grpc_build_system.bzl", "grpc_cc_test", "grpc_package")

licenses(["notice"])

grpc_package(
    name = "test/core/transport/h2rust",
    features = [
        "layering_check",
        "parse_headers",
    ],
)

grpc_cc_test(
    name = "h2rust_transport_test",
    srcs = ["h2rust_transport_test.cc"],
    external_deps = [
        "absl/base:core_headers",
        "absl/status",
        "absl/strings",
        "absl/synchronization",
        "absl/time",
        "gtest",
    ],
    deps = [
        "//:channel_arg_names",
        "//src/core:channel_args",
        "//src/core:default_event_engine",
        "//src/core:event_engine_common",
        "//src/core:grpc_transport_h2rust",
        "//src/core:grpc_transport_h2rust_internal",
        "//src/core:http2_status",
        "//src/core:memory_quota",
        "//src/core:metadata_batch",
        "//src/core:resource_quota",
        "//src/core:slice",
        "//src/core:slice_buffer",
        "//test/core/test_util:grpc_test_util",
    ],
)
