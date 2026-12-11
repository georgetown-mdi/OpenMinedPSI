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

#ifndef PRIVATE_SET_INTERSECTION_CPP_PRIMITIVE_BENCH_H_
#define PRIVATE_SET_INTERSECTION_CPP_PRIMITIVE_BENCH_H_

#include <string>

namespace private_set_intersection {

// Bench only (spike/data-path-time, never merged). Times the curve primitives
// one PSI element needs, single thread, over the BoringSSL the engine links,
// on `curve` ("P-256" or "P-384"). Each operation runs once untimed over
// `calls` distinct inputs (the inputs element-0 to element-(calls-1), or the
// points derived from them), then `rounds` timed passes; batched operations
// run over chunks of `batch` points. Returns JSON: per operation, the
// microseconds a call of each round, or the reason it was not run.
std::string RunPrimitiveBench(const std::string& curve, int calls, int rounds,
                              int batch);

}  // namespace private_set_intersection

#endif  // PRIVATE_SET_INTERSECTION_CPP_PRIMITIVE_BENCH_H_
