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

#ifndef PRIVATE_SET_INTERSECTION_CPP_STAGE_PROFILE_H_
#define PRIVATE_SET_INTERSECTION_CPP_STAGE_PROFILE_H_

#include <chrono>
#include <cstdint>
#include <string>

// Bench only (spike/data-path-time, never merged): per-stage timers inside the
// PSI operations. While enabled, each Mark(stage) adds the time since the
// previous Mark (or Begin) to that stage, so the stages of one operation tile
// it from Begin to its last Mark. Disabled, a Mark is one branch. The state is
// process-global and not thread-safe: while it is enabled the per-element
// loops run on one thread (parallel_ec.cpp).
namespace private_set_intersection {
namespace stage_profile {

enum Stage : int {
  // Converting the JS arguments into C++ values.
  kInput = 0,
  // Parsing a serialized protobuf argument.
  kParse,
  // Per-element bookkeeping between the curve calls: the loop, storing each
  // result, freeing each element's temporaries.
  kLoop,
  // Hashing an input to the curve.
  kHash,
  // Decoding a compressed point.
  kDecode,
  // Scalar multiplication by the key or its inverse.
  kMul,
  // Encoding a point in compressed form, the affine conversion included.
  kEncode,
  // Moving elements between protobuf messages and C++ containers, and copying
  // messages.
  kProto,
  // Building or decoding the setup's container (Raw sort and permutation,
  // GCS, Bloom filter).
  kContainer,
  // Matching the decrypted elements against the container.
  kIntersect,
  // Serializing a protobuf message to bytes.
  kSerialize,
  // Building the JS return value.
  kOutput,
  // Freeing the operation's temporaries.
  kCleanup,
  kStageCount,
};

const char* StageName(int stage);

struct State {
  bool enabled = false;
  std::int64_t start_ns = 0;
  std::int64_t last_ns = 0;
  std::int64_t stage_ns[kStageCount] = {};
  std::int64_t marks[kStageCount] = {};
};

extern State g_state;

inline std::int64_t NowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

inline bool Enabled() { return g_state.enabled; }

// Starts an operation's span.
inline void Begin() {
  if (!g_state.enabled) return;
  g_state.start_ns = g_state.last_ns = NowNs();
}

inline void Mark(Stage stage) {
  if (!g_state.enabled) return;
  const std::int64_t now = NowNs();
  g_state.stage_ns[stage] += now - g_state.last_ns;
  g_state.marks[stage] += 1;
  g_state.last_ns = now;
}

void SetEnabled(bool enabled);

// Zeroes the accumulated stages.
void Reset();

// {"spanNs": <Begin to the last Mark>, "marks": <count>, "stages": {<name>:
// <ns>, ...}}, listing only the stages that were marked.
std::string ToJson();

}  // namespace stage_profile
}  // namespace private_set_intersection

#endif  // PRIVATE_SET_INTERSECTION_CPP_STAGE_PROFILE_H_
