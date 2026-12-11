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

#include "private_set_intersection/cpp/parallel_ec.h"

#include <atomic>

namespace private_set_intersection {
namespace {
std::atomic<int> g_max_threads{0};
}  // namespace

void SetMaxThreads(int max_threads) {
  g_max_threads.store(max_threads > 0 ? max_threads : 0);
}

int MaxThreads() { return g_max_threads.load(); }
}  // namespace private_set_intersection

// The threaded implementation exists only for native builds that opt in via
// PSI_ENABLE_THREADS. Under emscripten (WASM, built with USE_PTHREADS=0) this
// translation unit is intentionally empty and the single-threaded loops in
// psi_server.cpp / psi_client.cpp are used instead.
#if defined(PSI_ENABLE_THREADS) && !defined(__EMSCRIPTEN__)

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

#include "absl/status/statusor.h"
#include "private_set_intersection/cpp/progress.h"
#include "private_set_intersection/cpp/stage_profile.h"

namespace private_set_intersection {
namespace {

// Below kMinInputsForThreads inputs the thread spawn + per-shard key setup
// costs outweigh the parallel speedup, so run single-threaded. Otherwise cap
// the thread count so each shard still processes a worthwhile chunk. These are
// throughput tunables, not correctness parameters -- the output is identical
// for any thread count.
constexpr std::size_t kMinInputsForThreads = 1024;
constexpr std::size_t kMinInputsPerThread = 512;

std::size_t ChooseThreadCount(std::size_t n) {
  if (n < kMinInputsForThreads) return 1;
  // The stage timers are process-global, so they need one thread.
  if (stage_profile::Enabled()) return 1;
  const unsigned hardware = std::thread::hardware_concurrency();
  std::size_t hw = hardware == 0 ? 1 : static_cast<std::size_t>(hardware);
  if (MaxThreads() > 0) {
    hw = std::min<std::size_t>(hw, static_cast<std::size_t>(MaxThreads()));
  }
  const std::size_t by_work = n / kMinInputsPerThread;
  return std::max<std::size_t>(1, std::min<std::size_t>(hw, by_work));
}

using ElementOp = std::function<absl::StatusOr<std::string>(
    CommutativeCipher*, const std::string&)>;

// Applies `op` to every input using `primary` for the first shard and a
// clone of it for each additional shard, writing results by absolute
// index. Publishes the running processed count to `progress` (the caller has
// already reset it to 0). Returns the first shard error, if any.
absl::Status TransformElements(CommutativeCipher* primary,
                               absl::Span<const std::string> inputs,
                               const ElementOp& op, int32_t* progress,
                               std::vector<std::string>* outputs) {
  const std::size_t n = inputs.size();
  outputs->assign(n, std::string());
  if (n == 0) return absl::OkStatus();

  const std::size_t num_threads = ChooseThreadCount(n);
  if (num_threads <= 1) {
    ProgressCounter counter(progress);
    for (std::size_t i = 0; i < n; ++i) {
      absl::StatusOr<std::string> encrypted = op(primary, inputs[i]);
      if (!encrypted.ok()) return encrypted.status();
      (*outputs)[i] = *std::move(encrypted);
      counter.Increment();
    }
    return absl::OkStatus();
  }

  // Shards other than 0 must not touch `primary`'s scratch state, so each gets
  // its own clone, made here on the calling thread before any shard runs.
  // Clone() zeroes its transport copy of the key; each clone still holds its
  // own key copy, which the upstream EC cipher does not cleanse on destruction.
  std::vector<std::unique_ptr<CommutativeCipher>> clones(num_threads);
  for (std::size_t t = 1; t < num_threads; ++t) {
    absl::StatusOr<std::unique_ptr<CommutativeCipher>> clone = primary->Clone();
    if (!clone.ok()) return clone.status();
    clones[t] = *std::move(clone);
  }

  // Contiguous shards. Distinct index ranges write to distinct vector elements,
  // so there is no data race on `outputs` (it is pre-sized, never reallocated).
  std::vector<std::pair<std::size_t, std::size_t>> ranges(num_threads);
  const std::size_t base = n / num_threads;
  const std::size_t remainder = n % num_threads;
  std::size_t start = 0;
  for (std::size_t t = 0; t < num_threads; ++t) {
    const std::size_t len = base + (t < remainder ? 1 : 0);
    ranges[t] = {start, start + len};
    start += len;
  }

  std::vector<absl::Status> shard_status(num_threads, absl::OkStatus());

  const auto run_shard = [&](std::size_t t) {
    // Convert any exception (e.g. std::bad_alloc constructing a result string)
    // into a shard error: escaping a worker thread it would std::terminate, and
    // escaping the calling thread it would unwind past the join below.
    try {
      CommutativeCipher* cipher = t == 0 ? primary : clones[t].get();
      // Each shard batches its own contribution into the shared progress slot.
      ProgressCounter counter(progress);
      for (std::size_t i = ranges[t].first; i < ranges[t].second; ++i) {
        absl::StatusOr<std::string> encrypted = op(cipher, inputs[i]);
        if (!encrypted.ok()) {
          shard_status[t] = encrypted.status();
          return;
        }
        (*outputs)[i] = *std::move(encrypted);
        counter.Increment();
      }
    } catch (...) {
      shard_status[t] =
          absl::ResourceExhaustedError("elliptic-curve shard failed");
    }
  };

  std::vector<std::thread> threads;
  threads.reserve(num_threads - 1);
  std::size_t next_shard = 1;
  try {
    for (; next_shard < num_threads; ++next_shard) {
      threads.emplace_back(run_shard, next_shard);
    }
  } catch (...) {
    // std::thread construction can fail (e.g. EAGAIN under thread pressure).
    // Run the shards that could not be spawned on the calling thread below,
    // rather than letting the already-spawned joinable threads reach
    // std::terminate as the vector unwinds. The result is identical, just less
    // parallel.
  }
  run_shard(0);  // the calling thread owns shard 0
  for (std::size_t t = next_shard; t < num_threads; ++t) {
    run_shard(t);  // any shards that were not spawned above
  }
  for (std::thread& thread : threads) thread.join();

  for (const absl::Status& status : shard_status) {
    if (!status.ok()) return status;
  }
  return absl::OkStatus();
}

}  // namespace

absl::Status EncryptElements(CommutativeCipher* primary,
                             absl::Span<const std::string> inputs,
                             std::vector<std::string>* outputs,
                             int32_t* progress) {
  return TransformElements(
      primary, inputs,
      [](CommutativeCipher* cipher, const std::string& input) {
        return cipher->Encrypt(input);
      },
      progress, outputs);
}

absl::Status ReEncryptElements(CommutativeCipher* primary,
                               absl::Span<const std::string> inputs,
                               std::vector<std::string>* outputs,
                               int32_t* progress) {
  return TransformElements(
      primary, inputs,
      [](CommutativeCipher* cipher, const std::string& input) {
        return cipher->ReEncrypt(input);
      },
      progress, outputs);
}

absl::Status DecryptElements(CommutativeCipher* primary,
                             absl::Span<const std::string> inputs,
                             std::vector<std::string>* outputs,
                             int32_t* progress) {
  return TransformElements(
      primary, inputs,
      [](CommutativeCipher* cipher, const std::string& input) {
        return cipher->Decrypt(input);
      },
      progress, outputs);
}

}  // namespace private_set_intersection

#endif  // PSI_ENABLE_THREADS && !__EMSCRIPTEN__
