//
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
//

#include <grpc/grpc.h>

#include <string>
#include <utility>
#include <vector>

#include "src/core/lib/channel/channel_args.h"
#include "src/core/load_balancing/address_filtering.h"
#include "src/core/load_balancing/lb_policy.h"
#include "src/core/resolver/endpoint_addresses.h"
#include "src/core/util/json/json.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/ref_counted_string.h"
#include "src/core/util/work_serializer.h"
#include "test/core/load_balancing/lb_policy_test_lib.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace testing {
namespace {

class PriorityTest : public LoadBalancingPolicyTest {
 protected:
  PriorityTest() : LoadBalancingPolicyTest("priority_experimental") {}

  static RefCountedPtr<LoadBalancingPolicy::Config> MakePriorityConfig(
      const std::vector<std::string>& priorities) {
    Json::Object children_json;
    Json::Array priorities_json;
    for (const auto& name : priorities) {
      children_json[name] = Json::FromObject({
          {"config", Json::FromArray({Json::FromObject(
                         {{"pick_first", Json::FromObject({})}})})},
      });
      priorities_json.push_back(Json::FromString(name));
    }
    return MakeConfig(Json::FromArray({Json::FromObject(
        {{"priority_experimental",
          Json::FromObject(
              {{"children", Json::FromObject(std::move(children_json))},
               {"priorities",
                Json::FromArray(std::move(priorities_json))}})}})}));
  }

  static EndpointAddresses MakePriorityEndpoint(
      absl::string_view address, absl::string_view priority_name) {
    return MakeEndpointAddresses(
        {address}, ChannelArgs().SetObject(MakeRefCounted<HierarchicalPathArg>(
                       std::vector<RefCountedStringValue>{
                           RefCountedStringValue(priority_name)})));
  }
};

TEST_F(PriorityTest, ExitIdleAfterEmptyPrioritiesDoesNotCrash) {
  constexpr absl::string_view kAddr = "ipv4:127.0.0.1:441";
  // Select priority 0 so current_priority_ == 0.
  EXPECT_EQ(ApplyUpdate(BuildUpdate({MakePriorityEndpoint(kAddr, "p0")},
                                    MakePriorityConfig({"p0"})),
                        lb_policy()),
            absl::OkStatus());
  auto* sc = FindSubchannel(kAddr);
  ASSERT_NE(sc, nullptr);
  EXPECT_TRUE(sc->ConnectionRequested());
  auto picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ASSERT_NE(picker, nullptr);
  // Replace with an empty priorities list. ChoosePriorityLocked() must reset
  // current_priority_ before reporting TRANSIENT_FAILURE.
  EXPECT_EQ(ApplyUpdate(BuildUpdate(std::vector<EndpointAddresses>{},
                                    MakePriorityConfig({})),
                        lb_policy()),
            absl::OkStatus());
  ExpectTransientFailureUpdate(
      absl::UnavailableError("priority policy has empty priority list"));
  // Invoking ExitIdleLocked() directly and via the stale QueuePicker must be
  // safe no-ops rather than reading config_->priorities()[0] out of bounds.
  work_serializer_->Run([&]() { lb_policy()->ExitIdleLocked(); });
  DrainPendingWork();
  ExpectPickQueued(picker.get(),
                   "priority: waiting for initial picker from child p0");
  DrainPendingWork();
}

}  // namespace
}  // namespace testing
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestEnvironment env(&argc, argv);
  return RUN_ALL_TESTS();
}
