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

#include "private_set_intersection/cpp/primitive_bench.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "openssl/bn.h"
#include "openssl/ec.h"
#include "openssl/err.h"
#include "openssl/nid.h"
#include "private_join_and_compute/crypto/context.h"
#include "private_join_and_compute/crypto/ec_group.h"
#include "private_join_and_compute/crypto/ec_point.h"
#include "private_set_intersection/cpp/stage_profile.h"

// Added to the vendored BoringSSL by
// patches/boringssl_bench_affine_batch.patch.
extern "C" int EC_bench_points_to_affine(const EC_GROUP* group,
                                         const EC_POINT* const* points,
                                         size_t num, int batch, uint8_t* out,
                                         size_t stride);

namespace private_set_intersection {

namespace {

using ::private_join_and_compute::Context;
using ::private_join_and_compute::ECGroup;
using stage_profile::NowNs;

// The DST the engine's SSWU_RO suites hash with (ec_commutative_cipher.cc).
constexpr absl::string_view kDst = "ECCommutativeCipher";

struct PointFree {
  void operator()(EC_POINT* point) const { EC_POINT_free(point); }
};
using Point = std::unique_ptr<EC_POINT, PointFree>;

struct GroupFree {
  void operator()(EC_GROUP* group) const { EC_GROUP_free(group); }
};

struct BnFree {
  void operator()(BIGNUM* bn) const { BN_free(bn); }
};
using Bn = std::unique_ptr<BIGNUM, BnFree>;

struct CtxFree {
  void operator()(BN_CTX* ctx) const { BN_CTX_free(ctx); }
};

std::string OpenSslError() {
  const uint32_t code = ERR_get_error();
  ERR_clear_error();
  char buffer[256];
  ERR_error_string_n(code, buffer, sizeof(buffer));
  return buffer;
}

std::string JsonString(absl::string_view text) {
  std::string out = "\"";
  for (char c : text) {
    if (c == '"' || c == '\\') out.push_back('\\');
    if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
  }
  out.push_back('"');
  return out;
}

class Report {
 public:
  // Runs `pass` (one pass over the op's `count` calls; false on failure) once
  // untimed and then `rounds` times timed.
  template <typename Pass>
  void Time(absl::string_view name, int rounds, std::size_t count,
            const Pass& pass) {
    if (count == 0) return Skip(name, "no calls");
    if (!pass()) return Skip(name, OpenSslError());
    std::string per_call;
    for (int r = 0; r < rounds; ++r) {
      const std::int64_t t0 = NowNs();
      if (!pass()) return Skip(name, OpenSslError());
      const std::int64_t ns = NowNs() - t0;
      absl::StrAppend(
          &per_call, r == 0 ? "" : ",",
          static_cast<double>(ns) / 1000.0 / static_cast<double>(count));
    }
    absl::StrAppend(&ops_, ops_.empty() ? "" : ",", JsonString(name),
                    ":{\"calls\":", count, ",\"usPerCall\":[", per_call, "]}");
  }

  void Skip(absl::string_view name, absl::string_view reason) {
    absl::StrAppend(&skipped_, skipped_.empty() ? "" : ",", JsonString(name),
                    ":", JsonString(reason));
  }

  std::string ops() const { return ops_; }
  std::string skipped() const { return skipped_; }

 private:
  std::string ops_;
  std::string skipped_;
};

// The time of one steady_clock read, which each stage_profile Mark costs.
double ClockReadNs() {
  constexpr int kReads = 100000;
  std::int64_t sink = 0;
  const std::int64_t t0 = NowNs();
  for (int i = 0; i < kReads; ++i) sink ^= NowNs();
  const std::int64_t ns = NowNs() - t0;
  return sink == 42 ? 0.0 : static_cast<double>(ns) / kReads;
}

// Times the batched and per-point affine conversions over `points` in chunks
// of `batch`, with and without the compressed encoding.
void TimeAffine(Report& report, absl::string_view prefix, const EC_GROUP* group,
                const std::vector<Point>& points, int rounds,
                std::size_t batch) {
  std::vector<const EC_POINT*> raw;
  for (const Point& point : points) raw.push_back(point.get());
  const std::size_t chunks = batch == 0 ? 0 : raw.size() / batch;
  const std::size_t count = chunks * batch;
  const std::size_t stride = EC_POINT_point2oct(
      group, raw[0], POINT_CONVERSION_COMPRESSED, nullptr, 0, nullptr);
  std::vector<uint8_t> out(batch * stride);
  for (int batched = 0; batched <= 1; ++batched) {
    for (int encode = 0; encode <= 1; ++encode) {
      const std::string name =
          absl::StrCat(prefix, batched ? "affineBatch" : "affineEach",
                       encode ? "Encode" : "");
      if (batched && EC_bench_points_to_affine(group, raw.data(),
                                               std::min<std::size_t>(batch, 2),
                                               1, nullptr, 0) != 1) {
        ERR_clear_error();
        report.Skip(name,
                    "the group's EC_METHOD has no jacobian_to_affine_batch");
        continue;
      }
      report.Time(name, rounds, count, [&] {
        for (std::size_t c = 0; c < chunks; ++c) {
          if (EC_bench_points_to_affine(group, raw.data() + c * batch, batch,
                                        batched, encode ? out.data() : nullptr,
                                        stride) != 1) {
            return false;
          }
        }
        return true;
      });
    }
  }
}

// A copy of the built-in `group` on BoringSSL's generic Montgomery method
// (EC_GROUP_new_curve_GFp), which P-384 runs on and the built-in P-256 does
// not.
EC_GROUP* GenericCopy(const EC_GROUP* group, BN_CTX* ctx) {
  Bn p(BN_new()), a(BN_new()), b(BN_new()), x(BN_new()), y(BN_new());
  if (!EC_GROUP_get_curve_GFp(group, p.get(), a.get(), b.get(), ctx) ||
      !EC_POINT_get_affine_coordinates_GFp(
          group, EC_GROUP_get0_generator(group), x.get(), y.get(), ctx)) {
    return nullptr;
  }
  EC_GROUP* generic = EC_GROUP_new_curve_GFp(p.get(), a.get(), b.get(), ctx);
  if (generic == nullptr) return nullptr;
  Point generator(EC_POINT_new(generic));
  if (!generator ||
      !EC_POINT_set_affine_coordinates_GFp(generic, generator.get(), x.get(),
                                           y.get(), ctx) ||
      !EC_GROUP_set_generator(generic, generator.get(),
                              EC_GROUP_get0_order(group), BN_value_one())) {
    EC_GROUP_free(generic);
    return nullptr;
  }
  return generic;
}

}  // namespace

std::string RunPrimitiveBench(const std::string& curve, int calls, int rounds,
                              int batch) {
  int nid;
  if (curve == "P-256") {
    nid = NID_X9_62_prime256v1;
  } else if (curve == "P-384") {
    nid = NID_secp384r1;
  } else {
    return absl::StrCat("{\"error\":", JsonString("unknown curve " + curve),
                        "}");
  }
  const std::size_t n = calls > 0 ? static_cast<std::size_t>(calls) : 0;
  const std::size_t chunk = batch > 0 ? static_cast<std::size_t>(batch) : 0;
  Report report;

  Context context;
  auto engine_group = ECGroup::Create(nid, &context);
  if (!engine_group.ok()) {
    return absl::StrCat(
        "{\"error\":", JsonString(engine_group.status().message()), "}");
  }
  std::unique_ptr<EC_GROUP, GroupFree> group(EC_GROUP_new_by_curve_name(nid));
  std::unique_ptr<BN_CTX, CtxFree> ctx(BN_CTX_new());
  const EC_GROUP* g = group.get();

  Bn key(BN_new());
  do {
    BN_rand_range(key.get(), EC_GROUP_get0_order(g));
  } while (BN_is_zero(key.get()));

  std::vector<std::string> inputs;
  for (std::size_t i = 0; i < n; ++i) {
    inputs.push_back(absl::StrCat("element-", i));
  }

  // The masked elements the engine's ReEncrypt and Decrypt read: H(x) * key,
  // compressed; their decoded points (Z = 1); and those points times the key
  // (Jacobian, Z != 1), as the engine encodes them.
  const auto hash = [&](EC_POINT* out, const std::string& input) {
    const auto* dst = reinterpret_cast<const uint8_t*>(kDst.data());
    const auto* msg = reinterpret_cast<const uint8_t*>(input.data());
    return nid == NID_X9_62_prime256v1
               ? EC_hash_to_curve_p256_xmd_sha256_sswu(g, out, dst, kDst.size(),
                                                       msg, input.size())
               : EC_hash_to_curve_p384_xmd_sha384_sswu(g, out, dst, kDst.size(),
                                                       msg, input.size());
  };
  const std::size_t element_bytes =
      nid == NID_X9_62_prime256v1 ? std::size_t{33} : std::size_t{49};
  std::vector<std::string> encodings(n, std::string(element_bytes, '\0'));
  std::vector<Point> decoded, multiplied;
  Point scratch(EC_POINT_new(g));
  for (std::size_t i = 0; i < n; ++i) {
    Point point(EC_POINT_new(g));
    if (!hash(scratch.get(), inputs[i]) ||
        !EC_POINT_mul(g, point.get(), nullptr, scratch.get(), key.get(),
                      ctx.get()) ||
        EC_POINT_point2oct(g, point.get(), POINT_CONVERSION_COMPRESSED,
                           reinterpret_cast<uint8_t*>(encodings[i].data()),
                           element_bytes, ctx.get()) != element_bytes ||
        !EC_POINT_oct2point(g, point.get(),
                            reinterpret_cast<uint8_t*>(encodings[i].data()),
                            element_bytes, ctx.get())) {
      return absl::StrCat("{\"error\":", JsonString(OpenSslError()), "}");
    }
    Point product(EC_POINT_new(g));
    if (!EC_POINT_mul(g, product.get(), nullptr, point.get(), key.get(),
                      ctx.get())) {
      return absl::StrCat("{\"error\":", JsonString(OpenSslError()), "}");
    }
    decoded.push_back(std::move(point));
    multiplied.push_back(std::move(product));
  }

  if (nid == NID_X9_62_prime256v1) {
    report.Time("hashTaiSha256Engine", rounds, n, [&] {
      for (const std::string& input : inputs) {
        if (!engine_group->GetPointByHashingToCurveSha256(input).ok()) {
          return false;
        }
      }
      return true;
    });
  } else {
    report.Skip("hashTaiSha256Engine", "suite 0 is P-256 only");
  }
  report.Time("hashSswuRoEngine", rounds, n, [&] {
    for (const std::string& input : inputs) {
      if (!engine_group->GetPointByHashingToCurveSswuRo(input, kDst).ok()) {
        return false;
      }
    }
    return true;
  });
  report.Time("hashSswuRo", rounds, n, [&] {
    for (const std::string& input : inputs) {
      if (!hash(scratch.get(), input)) return false;
    }
    return true;
  });
  report.Time("decode", rounds, n, [&] {
    for (const std::string& encoding : encodings) {
      if (!EC_POINT_oct2point(g, scratch.get(),
                              reinterpret_cast<const uint8_t*>(encoding.data()),
                              encoding.size(), ctx.get())) {
        return false;
      }
    }
    return true;
  });
  report.Time("mul", rounds, n, [&] {
    for (const Point& point : decoded) {
      if (!EC_POINT_mul(g, scratch.get(), nullptr, point.get(), key.get(),
                        ctx.get())) {
        return false;
      }
    }
    return true;
  });
  std::vector<uint8_t> encoded(element_bytes);
  report.Time("encode", rounds, n, [&] {
    for (const Point& point : multiplied) {
      if (EC_POINT_point2oct(g, point.get(), POINT_CONVERSION_COMPRESSED,
                             encoded.data(), encoded.size(),
                             ctx.get()) != element_bytes) {
        return false;
      }
    }
    return true;
  });
  if (n > 0) TimeAffine(report, "", g, multiplied, rounds, chunk);

  if (nid == NID_X9_62_prime256v1 && n > 0) {
    std::unique_ptr<EC_GROUP, GroupFree> generic(GenericCopy(g, ctx.get()));
    if (!generic) {
      report.Skip("genericMont", OpenSslError());
    } else {
      std::vector<Point> generic_decoded, generic_multiplied;
      for (std::size_t i = 0; i < n; ++i) {
        Point point(EC_POINT_new(generic.get()));
        Point product(EC_POINT_new(generic.get()));
        if (!EC_POINT_oct2point(
                generic.get(), point.get(),
                reinterpret_cast<const uint8_t*>(encodings[i].data()),
                element_bytes, ctx.get()) ||
            !EC_POINT_mul(generic.get(), product.get(), nullptr, point.get(),
                          key.get(), ctx.get())) {
          return absl::StrCat("{\"error\":", JsonString(OpenSslError()), "}");
        }
        generic_decoded.push_back(std::move(point));
        generic_multiplied.push_back(std::move(product));
      }
      Point generic_scratch(EC_POINT_new(generic.get()));
      report.Time("genericMont.mul", rounds, n, [&] {
        for (const Point& point : generic_decoded) {
          if (!EC_POINT_mul(generic.get(), generic_scratch.get(), nullptr,
                            point.get(), key.get(), ctx.get())) {
            return false;
          }
        }
        return true;
      });
      TimeAffine(report, "genericMont.", generic.get(), generic_multiplied,
                 rounds, chunk);
    }
  }

  return absl::StrCat("{\"curve\":", JsonString(curve), ",\"calls\":", n,
                      ",\"rounds\":", rounds, ",\"batch\":", chunk,
                      ",\"clockReadNs\":", ClockReadNs(), ",\"ops\":{",
                      report.ops(), "},\"skipped\":{", report.skipped(), "}}");
}

}  // namespace private_set_intersection
