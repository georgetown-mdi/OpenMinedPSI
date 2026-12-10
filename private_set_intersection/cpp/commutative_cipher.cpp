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

#include "private_set_intersection/cpp/commutative_cipher.h"

#include <utility>

#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "openssl/mem.h"
#include "openssl/obj_mac.h"
#include "private_join_and_compute/crypto/ec_commutative_cipher.h"

namespace private_set_intersection {

namespace {

using ::private_join_and_compute::ECCommutativeCipher;

struct EcParams {
  int curve_id;
  ECCommutativeCipher::HashType hash_type;
};

absl::StatusOr<EcParams> EcParamsFor(CipherSuite suite) {
  switch (suite) {
    case CipherSuite::kP256Sha256:
      return EcParams{NID_X9_62_prime256v1, ECCommutativeCipher::SHA256};
    case CipherSuite::kP256SswuRo:
      return EcParams{NID_X9_62_prime256v1, ECCommutativeCipher::SSWU_RO};
    case CipherSuite::kP384SswuRo:
      return EcParams{NID_secp384r1, ECCommutativeCipher::SSWU_RO};
    case CipherSuite::kRistretto255:
      return absl::UnimplementedError("the ristretto255 suite is not built");
  }
  return absl::InvalidArgumentError("unknown cipher suite");
}

class EcCipher : public CommutativeCipher {
 public:
  EcCipher(CipherSuite suite, std::unique_ptr<ECCommutativeCipher> cipher)
      : suite_(suite), cipher_(std::move(cipher)) {}

  absl::StatusOr<std::string> Encrypt(absl::string_view plaintext) override {
    return cipher_->Encrypt(plaintext);
  }

  absl::StatusOr<std::string> ReEncrypt(absl::string_view ciphertext) override {
    return cipher_->ReEncrypt(ciphertext);
  }

  absl::StatusOr<std::string> Decrypt(absl::string_view ciphertext) override {
    return cipher_->Decrypt(ciphertext);
  }

  std::string GetPrivateKeyBytes() const override {
    std::string key = cipher_->GetPrivateKeyBytes();
    const std::size_t size = KeyBytes(suite_);
    if (key.size() < size) key.insert(key.begin(), size - key.size(), '\0');
    return key;
  }

  absl::StatusOr<std::unique_ptr<CommutativeCipher>> Clone() const override {
    std::string key = GetPrivateKeyBytes();
    absl::StatusOr<std::unique_ptr<CommutativeCipher>> clone =
        CreateCipherFromKey(suite_, key);
    OPENSSL_cleanse(key.data(), key.size());
    return clone;
  }

  CipherSuite suite() const override { return suite_; }

 private:
  const CipherSuite suite_;
  std::unique_ptr<ECCommutativeCipher> cipher_;
};

}  // namespace

absl::StatusOr<CipherSuite> CipherSuiteFromId(int id) {
  switch (id) {
    case static_cast<int>(CipherSuite::kP256Sha256):
    case static_cast<int>(CipherSuite::kP256SswuRo):
    case static_cast<int>(CipherSuite::kP384SswuRo):
    case static_cast<int>(CipherSuite::kRistretto255):
      return static_cast<CipherSuite>(id);
  }
  return absl::InvalidArgumentError(
      absl::StrCat("unknown cipher suite id ", id));
}

std::size_t ElementBytes(CipherSuite suite) {
  switch (suite) {
    case CipherSuite::kP256Sha256:
    case CipherSuite::kP256SswuRo:
      return 33;
    case CipherSuite::kP384SswuRo:
      return 49;
    case CipherSuite::kRistretto255:
      return 32;
  }
  return 0;
}

std::size_t KeyBytes(CipherSuite suite) {
  switch (suite) {
    case CipherSuite::kP256Sha256:
    case CipherSuite::kP256SswuRo:
      return 32;
    case CipherSuite::kP384SswuRo:
      return 48;
    case CipherSuite::kRistretto255:
      return 32;
  }
  return 0;
}

absl::StatusOr<std::unique_ptr<CommutativeCipher>> CreateCipherWithNewKey(
    CipherSuite suite) {
  ASSIGN_OR_RETURN(EcParams params, EcParamsFor(suite));
  ASSIGN_OR_RETURN(auto cipher, ECCommutativeCipher::CreateWithNewKey(
                                    params.curve_id, params.hash_type));
  return std::unique_ptr<CommutativeCipher>(
      new EcCipher(suite, std::move(cipher)));
}

absl::StatusOr<std::unique_ptr<CommutativeCipher>> CreateCipherFromKey(
    CipherSuite suite, absl::string_view key_bytes) {
  ASSIGN_OR_RETURN(EcParams params, EcParamsFor(suite));
  ASSIGN_OR_RETURN(auto cipher,
                   ECCommutativeCipher::CreateFromKey(
                       params.curve_id, key_bytes, params.hash_type));
  return std::unique_ptr<CommutativeCipher>(
      new EcCipher(suite, std::move(cipher)));
}

}  // namespace private_set_intersection
