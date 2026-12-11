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

// Bench only (spike/data-path-time, never merged): the entry points
// scripts/data-path-bench.mjs drives, in the bench WebAssembly module. The
// native addon exports the same names (napi/psi_napi.cpp).

#include <string>

#include "emscripten/bind.h"
#include "private_set_intersection/cpp/parallel_ec.h"
#include "private_set_intersection/cpp/primitive_bench.h"
#include "private_set_intersection/cpp/stage_profile.h"

EMSCRIPTEN_BINDINGS(PSI_Bench) {
  namespace stage_profile = private_set_intersection::stage_profile;
  emscripten::function(
      "benchPrimitives",
      emscripten::optional_override(
          [](std::string curve, int calls, int rounds, int batch) {
            return private_set_intersection::RunPrimitiveBench(curve, calls,
                                                               rounds, batch);
          }));
  emscripten::function("benchProfileEnable",
                       emscripten::optional_override([](bool enabled) {
                         stage_profile::SetEnabled(enabled);
                       }));
  emscripten::function("benchProfileReset", emscripten::optional_override([]() {
                         stage_profile::Reset();
                       }));
  emscripten::function("benchProfileRead", emscripten::optional_override([]() {
                         return stage_profile::ToJson();
                       }));
  emscripten::function("benchSetMaxThreads",
                       emscripten::optional_override([](int max_threads) {
                         private_set_intersection::SetMaxThreads(max_threads);
                       }));
}
