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

#include <grpc/impl/channel_arg_names.h>

#include <memory>
#include <vector>

#include "src/core/lib/channel/channel_args.h"
#include "test/core/end2end/end2end_tests.h"
#include "test/core/end2end/fixtures/secure_fixture.h"

namespace grpc_core {

namespace {

class H2RustInsecureFixture : public InsecureFixture {
 public:
  ChannelArgs MutateClientArgs(ChannelArgs args) override {
    return args.SetIfUnset(GRPC_ARG_ENABLE_RETRIES, false);
  }
};

}  // namespace

std::vector<CoreTestConfiguration> End2endTestConfigs() {
  return {
      CoreTestConfiguration{
          /*name=*/"H2RustFullstack",
          /*feature_mask=*/FEATURE_MASK_SUPPORTS_CLIENT_CHANNEL |
              FEATURE_MASK_IS_HTTP2 | FEATURE_MASK_IS_CALL_V3 |
              FEATURE_MASK_DOES_NOT_SUPPORT_RETRY | FEATURE_MASK_DO_NOT_FUZZ,
          /*overridden_call_host=*/nullptr,
          /*create_fixture=*/
          [](const ChannelArgs&, const ChannelArgs&) {
            return std::make_unique<H2RustInsecureFixture>();
          },
          /*include_test_suites=*/
          "CoreEnd2endTests|CoreDeadlineTests|CoreLargeSendTests|"
          "CoreClientChannelTests|CoreDeadlineSingleHopTests|"
          "Http2Tests|Http2SingleHopTests",
          /*include_specific_tests=*/"",
          /*exclude_specific_tests=*/""},
  };
}

}  // namespace grpc_core
