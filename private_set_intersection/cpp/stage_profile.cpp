//
// Copyright 2020 the authors listed in CONTRIBUTORS.md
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

#include "private_set_intersection/cpp/stage_profile.h"

#include "absl/strings/str_cat.h"

namespace private_set_intersection {
namespace stage_profile {

State g_state;

const char* StageName(int stage) {
  static const char* const kNames[kStageCount] = {
      "input",     "parse",  "loop",    "hash",      "decode",
      "mul",       "encode", "proto",   "container", "intersect",
      "serialize", "output", "cleanup",
  };
  return stage >= 0 && stage < kStageCount ? kNames[stage] : "unknown";
}

void SetEnabled(bool enabled) {
  g_state.enabled = enabled;
  Reset();
}

void Reset() {
  g_state.start_ns = g_state.last_ns = NowNs();
  for (int i = 0; i < kStageCount; ++i) {
    g_state.stage_ns[i] = 0;
    g_state.marks[i] = 0;
  }
}

std::string ToJson() {
  std::int64_t marks = 0;
  std::string stages;
  for (int i = 0; i < kStageCount; ++i) {
    marks += g_state.marks[i];
    if (g_state.marks[i] == 0) continue;
    absl::StrAppend(&stages, stages.empty() ? "" : ",", "\"", StageName(i),
                    "\":", g_state.stage_ns[i]);
  }
  return absl::StrCat("{\"spanNs\":", g_state.last_ns - g_state.start_ns,
                      ",\"marks\":", marks, ",\"stages\":{", stages, "}}");
}

}  // namespace stage_profile
}  // namespace private_set_intersection
