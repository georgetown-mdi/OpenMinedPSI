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

#ifndef PRIVATE_SET_INTERSECTION_CPP_COMMUTATIVE_CIPHER_H_
#define PRIVATE_SET_INTERSECTION_CPP_COMMUTATIVE_CIPHER_H_

#include <cstddef>
#include <memory>
#include <string>

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
// ASSIGN_OR_RETURN, which the PSI classes and their callers use.
#include "private_join_and_compute/util/status_macros.h"

namespace private_set_intersection {

// The group and hash-to-group a PSI party masks its elements with. Both
// parties of an exchange must use the same suite. The integer values are the
// ids the bindings take.
enum class CipherSuite : int {
  // NIST P-256, try-and-increment hashing with SHA-256: the library default.
  kP256Sha256 = 0,
  // NIST P-256, RFC 9380 P256_XMD:SHA-256_SSWU_RO_.
  kP256SswuRo = 1,
  // NIST P-384, RFC 9380 P384_XMD:SHA-384_SSWU_RO_.
  kP384SswuRo = 2,
  // ristretto255 (RFC 9496). Not built in this library yet.
  kRistretto255 = 3,
};

// The suite with the given binding id. INVALID_ARGUMENT for an unknown id.
absl::StatusOr<CipherSuite> CipherSuiteFromId(int id);

// The length of one encoded group element: a compressed point for the EC
// suites.
std::size_t ElementBytes(CipherSuite suite);

// The length of a private key as GetPrivateKeyBytes returns it.
std::size_t KeyBytes(CipherSuite suite);

// A commutative cipher over a prime-order group: Encrypt hashes a message to
// the group and multiplies by the key, ReEncrypt multiplies an encoded element
// by the key, and Decrypt multiplies by the key's inverse. An instance is not
// thread-safe; Clone gives an independent instance with the same key.
class CommutativeCipher {
 public:
  virtual ~CommutativeCipher() = default;

  virtual absl::StatusOr<std::string> Encrypt(absl::string_view plaintext) = 0;
  virtual absl::StatusOr<std::string> ReEncrypt(
      absl::string_view ciphertext) = 0;
  virtual absl::StatusOr<std::string> Decrypt(absl::string_view ciphertext) = 0;

  // The private key, exactly KeyBytes(suite()) bytes.
  virtual std::string GetPrivateKeyBytes() const = 0;

  virtual absl::StatusOr<std::unique_ptr<CommutativeCipher>> Clone() const = 0;

  virtual CipherSuite suite() const = 0;
};

absl::StatusOr<std::unique_ptr<CommutativeCipher>> CreateCipherWithNewKey(
    CipherSuite suite);

// A key shorter than KeyBytes(suite) is read as a big-endian integer, as if
// zero-padded on the left.
absl::StatusOr<std::unique_ptr<CommutativeCipher>> CreateCipherFromKey(
    CipherSuite suite, absl::string_view key_bytes);

}  // namespace private_set_intersection

#endif  // PRIVATE_SET_INTERSECTION_CPP_COMMUTATIVE_CIPHER_H_
