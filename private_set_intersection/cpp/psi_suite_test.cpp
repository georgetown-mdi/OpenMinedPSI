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

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"
#include "openssl/obj_mac.h"
#include "private_join_and_compute/crypto/context.h"
#include "private_join_and_compute/crypto/ec_group.h"
#include "private_join_and_compute/crypto/ec_point.h"
#include "private_set_intersection/cpp/commutative_cipher.h"
#include "private_set_intersection/cpp/psi_client.h"
#include "private_set_intersection/cpp/psi_match.h"
#include "private_set_intersection/cpp/psi_server.h"
#include "private_set_intersection/proto/psi.pb.h"
#include "util/status_matchers.h"

namespace private_set_intersection {
namespace {

using ::private_join_and_compute::Context;
using ::private_join_and_compute::ECGroup;
using ::private_join_and_compute::ECPoint;

std::string Hex(absl::string_view hex) {
  std::string bytes;
  EXPECT_TRUE(absl::HexStringToBytes(hex, &bytes)) << hex;
  return bytes;
}

std::string ToHex(absl::string_view bytes) {
  return absl::BytesToHexString(bytes);
}

// The P-384 group's RFC 9380 hash_to_curve, as ECCommutativeCipher's SSWU_RO
// hash type calls it.
std::string HashToP384(absl::string_view msg, absl::string_view dst,
                       bool compressed) {
  Context context;
  auto group = ECGroup::Create(NID_secp384r1, &context);
  EXPECT_TRUE(group.ok());
  auto point = group->GetPointByHashingToCurveSswuRo(msg, dst);
  EXPECT_TRUE(point.ok()) << point.status();
  auto bytes =
      compressed ? point->ToBytesCompressed() : point->ToBytesUnCompressed();
  EXPECT_TRUE(bytes.ok());
  return *bytes;
}

std::vector<std::string> Elements(const std::string& prefix, int count) {
  std::vector<std::string> out;
  out.reserve(count);
  for (int i = 0; i < count; ++i) out.push_back(absl::StrCat(prefix, i));
  return out;
}

// RFC 9380 Appendix J.2.1, P384_XMD:SHA-384_SSWU_RO_.
TEST(P384HashToCurve, MatchesRfc9380Vectors) {
  constexpr absl::string_view kDst =
      "QUUX-V01-CS02-with-P384_XMD:SHA-384_SSWU_RO_";
  struct Vector {
    std::string msg;
    absl::string_view x;
    absl::string_view y;
  };
  const std::vector<Vector> vectors = {
      {"",
       "eb9fe1b4f4e14e7140803c1d99d0a93cd823d2b024040f9c067a8eca1f5a2eeac9ad604"
       "973527a356f3fa3aeff0e4d83",
       "0c21708cff382b7f4643c07b105c2eaec2cead93a917d825601e63c8f21f6abd9abc22c"
       "93c2bed6f235954b25048bb1a"},
      {"abc",
       "e02fc1a5f44a7519419dd314e29863f30df55a514da2d655775a81d413003c4d4e7fd59"
       "af0826dfaad4200ac6f60abe1",
       "01f638d04d98677d65bef99aef1a12a70a4cbb9270ec55248c04530d8bc1f8f90f8a6a8"
       "59a7c1f1ddccedf8f96d675f6"},
      {"abcdef0123456789",
       "bdecc1c1d870624965f19505be50459d363c71a699a496ab672f9a5d6b78676400926fb"
       "ceee6fcd1780fe86e62b2aa89",
       "57cf1f99b5ee00f3c201139b3bfe4dd30a653193778d89a0accc5e0f47e46e4e4b85a05"
       "95da29c9494c1814acafe183c"},
      {"q128_" + std::string(128, 'q'),
       "03c3a9f401b78c6c36a52f07eeee0ec1289f178adf78448f43a3850e0456f5dd7f7633d"
       "d31676d990eda32882ab486c0",
       "cc183d0d7bdfd0a3af05f50e16a3f2de4abbc523215bf57c848d5ea662482b8c1f43dc4"
       "53a93b94a8026db58f3f5d878"},
      {"a512_" + std::string(512, 'a'),
       "7b18d210b1f090ac701f65f606f6ca18fb8d081e3bc6cbd937c5604325f1cdea4c15c10"
       "a54ef303aabf2ea58bd9947a4",
       "ea857285a33abb516732915c353c75c576bf82ccc96adb63c094dde580021eddeafd91f"
       "8c0bfee6f636528f3d0c47fd2"},
  };
  for (const Vector& v : vectors) {
    EXPECT_EQ(ToHex(HashToP384(v.msg, kDst, /*compressed=*/false)),
              absl::StrCat("04", v.x, v.y))
        << "msg of " << v.msg.size() << " bytes";
  }
}

// The suite-2 cipher's Encrypt is that hash_to_curve under its own DST,
// followed by the scalar multiply ReEncrypt applies.
TEST(P384Cipher, EncryptIsSswuHashThenMultiply) {
  PSI_ASSERT_OK_AND_ASSIGN(auto cipher,
                           CreateCipherWithNewKey(CipherSuite::kP384SswuRo));
  for (const std::string& m : Elements("Element ", 8)) {
    PSI_ASSERT_OK_AND_ASSIGN(std::string encrypted, cipher->Encrypt(m));
    PSI_ASSERT_OK_AND_ASSIGN(std::string expected, cipher->ReEncrypt(HashToP384(
                                                       m, "ECCommutativeCipher",
                                                       /*compressed=*/true)));
    EXPECT_EQ(ToHex(encrypted), ToHex(expected));
  }
}

// RFC 9497 Appendix A.4.1, OPRF(P-384, SHA-384), mode 0: BlindedElement is
// Blind * HashToGroup(Input), EvaluationElement is skSm * BlindedElement.
TEST(P384Cipher, MatchesRfc9497OprfVectors) {
  const std::string kDst("HashToGroup-OPRFV1-\x00-P384-SHA384", 32);
  const std::string sk_sm = Hex(
      "dfe7ddc41a4646901184f2b432616c8ba6d452f9bcd0c4f75a5150ef2b2ed02ef40b8b92"
      "f60ae591bcabd72a6518f188");
  const std::string blind = Hex(
      "504650f53df8f16f6861633388936ea23338fa65ec36e0290022b48eb562889d89dbfa69"
      "1d1cde91517fa222ed7ad364");
  struct Vector {
    absl::string_view input;
    absl::string_view blinded;
    absl::string_view evaluated;
  };
  const std::vector<Vector> vectors = {
      {"00",
       "02a36bc90e6db34096346eaf8b7bc40ee1113582155ad3797003ce614c835a874343701"
       "d3f2debbd80d97cbe45de6e5f1f",
       "03af2a4fc94770d7a7bf3187ca9cc4faf3732049eded2442ee50fbddda58b70ae299936"
       "6f72498cdbc43e6f2fc184afe30"},
      {"5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a",
       "02def6f418e3484f67a124a2ce1bfb19de7a4af568ede6a1ebb2733882510ddd43d05f2"
       "b1ab5187936a55e50a847a8b900",
       "034e9b9a2960b536f2ef47d8608b21597ba400d5abfa1825fd21c36b75f927f396bf371"
       "6c96129d1fa4a77fa1d479c8d7b"},
  };
  PSI_ASSERT_OK_AND_ASSIGN(
      auto blind_cipher, CreateCipherFromKey(CipherSuite::kP384SswuRo, blind));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto server_cipher, CreateCipherFromKey(CipherSuite::kP384SswuRo, sk_sm));
  for (const Vector& v : vectors) {
    const std::string hashed =
        HashToP384(Hex(v.input), kDst, /*compressed=*/true);
    ASSERT_EQ(hashed.size(), 49u);

    PSI_ASSERT_OK_AND_ASSIGN(std::string blinded,
                             blind_cipher->ReEncrypt(hashed));
    EXPECT_EQ(ToHex(blinded), v.blinded);

    PSI_ASSERT_OK_AND_ASSIGN(std::string evaluated,
                             server_cipher->ReEncrypt(Hex(v.blinded)));
    EXPECT_EQ(ToHex(evaluated), v.evaluated);

    PSI_ASSERT_OK_AND_ASSIGN(std::string unblinded,
                             blind_cipher->Decrypt(Hex(v.blinded)));
    EXPECT_EQ(ToHex(unblinded), ToHex(hashed));
  }
}

TEST(CipherSuite, SizesAndIds) {
  EXPECT_EQ(ElementBytes(CipherSuite::kP256Sha256), 33u);
  EXPECT_EQ(ElementBytes(CipherSuite::kP256SswuRo), 33u);
  EXPECT_EQ(ElementBytes(CipherSuite::kP384SswuRo), 49u);
  EXPECT_EQ(KeyBytes(CipherSuite::kP256Sha256), 32u);
  EXPECT_EQ(KeyBytes(CipherSuite::kP256SswuRo), 32u);
  EXPECT_EQ(KeyBytes(CipherSuite::kP384SswuRo), 48u);
  for (int id = 0; id <= 3; ++id) {
    PSI_ASSERT_OK_AND_ASSIGN(CipherSuite suite, CipherSuiteFromId(id));
    EXPECT_EQ(static_cast<int>(suite), id);
  }
  EXPECT_EQ(CipherSuiteFromId(-1).status().code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(CipherSuiteFromId(4).status().code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(CreateCipherWithNewKey(CipherSuite::kRistretto255).status().code(),
            absl::StatusCode::kUnimplemented);
}

// Every suite's elements have its length and a compressed point's prefix, and
// the threaded native path agrees with one cipher applied element by element.
class SuiteRoundTrip : public ::testing::TestWithParam<CipherSuite> {};

TEST_P(SuiteRoundTrip, ElementsAndThreadedPathMatchSingleCipher) {
  const CipherSuite suite = GetParam();
  // Above parallel_ec's 1024-element threshold, so a PSI_ENABLE_THREADS build
  // shards every operation.
  constexpr int kCount = 4096;
  const std::vector<std::string> server_inputs = Elements("Element ", kCount);
  std::vector<std::string> client_inputs = Elements("Element ", kCount / 2);
  for (const std::string& extra : Elements("Other ", kCount / 2)) {
    client_inputs.push_back(extra);
  }

  PSI_ASSERT_OK_AND_ASSIGN(auto server,
                           PsiServer::CreateWithNewKey(true, suite));
  PSI_ASSERT_OK_AND_ASSIGN(auto client,
                           PsiClient::CreateWithNewKey(true, suite));
  EXPECT_EQ(server->GetPrivateKeyBytes().size(), KeyBytes(suite));
  EXPECT_EQ(client->GetPrivateKeyBytes().size(), KeyBytes(suite));

  PSI_ASSERT_OK_AND_ASSIGN(
      auto setup,
      server->CreateSetupMessage(0, -1, server_inputs, DataStructure::Raw));
  PSI_ASSERT_OK_AND_ASSIGN(auto request, client->CreateRequest(client_inputs));
  PSI_ASSERT_OK_AND_ASSIGN(auto response, server->ProcessRequest(request));

  PSI_ASSERT_OK_AND_ASSIGN(
      auto server_single,
      CreateCipherFromKey(suite, server->GetPrivateKeyBytes()));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto client_single,
      CreateCipherFromKey(suite, client->GetPrivateKeyBytes()));

  std::vector<std::string> expected_setup;
  for (const std::string& input : server_inputs) {
    PSI_ASSERT_OK_AND_ASSIGN(std::string e, server_single->Encrypt(input));
    expected_setup.push_back(e);
  }
  std::sort(expected_setup.begin(), expected_setup.end());
  ASSERT_EQ(setup.raw().encrypted_elements_size(), kCount);
  for (int i = 0; i < kCount; ++i) {
    const std::string& element = setup.raw().encrypted_elements(i);
    ASSERT_EQ(element.size(), ElementBytes(suite));
    ASSERT_TRUE(element[0] == 0x02 || element[0] == 0x03);
    ASSERT_EQ(element, expected_setup[i]);
  }

  ASSERT_EQ(request.encrypted_elements_size(), kCount);
  ASSERT_EQ(response.encrypted_elements_size(), kCount);
  for (int i = 0; i < kCount; ++i) {
    PSI_ASSERT_OK_AND_ASSIGN(std::string e,
                             client_single->Encrypt(client_inputs[i]));
    ASSERT_EQ(request.encrypted_elements(i), e);
    PSI_ASSERT_OK_AND_ASSIGN(std::string r, server_single->ReEncrypt(e));
    ASSERT_EQ(response.encrypted_elements(i), r);
    ASSERT_EQ(r.size(), ElementBytes(suite));
  }

  PSI_ASSERT_OK_AND_ASSIGN(std::vector<int64_t> intersection,
                           client->GetIntersection(setup, response));
  std::sort(intersection.begin(), intersection.end());
  std::vector<int64_t> expected_intersection;
  for (int64_t i = 0; i < kCount / 2; ++i) expected_intersection.push_back(i);
  EXPECT_EQ(intersection, expected_intersection);

  PSI_ASSERT_OK_AND_ASSIGN(auto match, client->CreateMatch());
  EXPECT_EQ(match->max_element_bytes(), ElementBytes(suite));
  ASSERT_TRUE(match->AddSetupBytes(setup.SerializeAsString()).ok());
  ASSERT_TRUE(match->SealSetup().ok());
  ASSERT_TRUE(match->MatchResponsePiece(response.SerializeAsString()).ok());
  PSI_ASSERT_OK_AND_ASSIGN(PsiMatchResult result, match->Finish());
  EXPECT_EQ(result.intersection_size, kCount / 2);
  EXPECT_EQ(result.decrypted_count, kCount);
}

INSTANTIATE_TEST_SUITE_P(Suites, SuiteRoundTrip,
                         ::testing::Values(CipherSuite::kP256Sha256,
                                           CipherSuite::kP256SswuRo,
                                           CipherSuite::kP384SswuRo));

TEST(P384Key, PaddedToKeyBytes) {
  // A key whose two leading bytes are zero still comes back as 48 bytes.
  std::string key = Hex(
      "0000ddc41a4646901184f2b432616c8ba6d452f9bcd0c4f75a5150ef2b2ed02ef40b8b92"
      "f60ae591bcabd72a6518f188");
  ASSERT_EQ(key.size(), 48u);
  PSI_ASSERT_OK_AND_ASSIGN(
      auto server,
      PsiServer::CreateFromKey(key, false, CipherSuite::kP384SswuRo));
  EXPECT_EQ(ToHex(server->GetPrivateKeyBytes()), ToHex(key));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto client,
      PsiClient::CreateFromKey(key, false, CipherSuite::kP384SswuRo));
  EXPECT_EQ(ToHex(client->GetPrivateKeyBytes()), ToHex(key));
}

TEST(P384Key, ShortKeyEqualsZeroPaddedKey) {
  const std::string short_key("bcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKL",
                              47);
  const std::string padded = std::string(1, '\0') + short_key;
  PSI_ASSERT_OK_AND_ASSIGN(
      auto a,
      PsiClient::CreateFromKey(short_key, false, CipherSuite::kP384SswuRo));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto b,
      PsiClient::CreateFromKey(padded, false, CipherSuite::kP384SswuRo));
  const std::vector<std::string> inputs = Elements("Element ", 16);
  PSI_ASSERT_OK_AND_ASSIGN(auto request_a, a->CreateRequest(inputs));
  PSI_ASSERT_OK_AND_ASSIGN(auto request_b, b->CreateRequest(inputs));
  ASSERT_EQ(request_a.encrypted_elements_size(), 16);
  for (int i = 0; i < 16; ++i) {
    EXPECT_EQ(request_a.encrypted_elements(i), request_b.encrypted_elements(i));
  }
  EXPECT_EQ(ToHex(a->GetPrivateKeyBytes()), ToHex(padded));
}

TEST(P384Key, OutOfRangeKeyRefused) {
  // The P-384 group order is below 2^384 - 1.
  const std::string too_big(48, '\xff');
  EXPECT_FALSE(
      PsiClient::CreateFromKey(too_big, false, CipherSuite::kP384SswuRo).ok());
  EXPECT_FALSE(PsiClient::CreateFromKey(std::string(48, '\0'), false,
                                        CipherSuite::kP384SswuRo)
                   .ok());
}

// A party on one suite refuses the other suite's elements.
TEST(SuiteMismatch, P256ElementsRefusedByP384) {
  PSI_ASSERT_OK_AND_ASSIGN(auto p256_client, PsiClient::CreateWithNewKey(true));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto p384_server,
      PsiServer::CreateWithNewKey(true, CipherSuite::kP384SswuRo));
  PSI_ASSERT_OK_AND_ASSIGN(auto request,
                           p256_client->CreateRequest(Elements("E", 4)));
  ASSERT_EQ(request.encrypted_elements(0).size(), 33u);
  EXPECT_EQ(p384_server->ProcessRequest(request).status().code(),
            absl::StatusCode::kInvalidArgument);

  // A P-384 match decrypts each response element: a 33-byte P-256 point is
  // not a P-384 encoding.
  PSI_ASSERT_OK_AND_ASSIGN(
      auto p384_client,
      PsiClient::CreateWithNewKey(true, CipherSuite::kP384SswuRo));
  PSI_ASSERT_OK_AND_ASSIGN(auto p384_match, p384_client->CreateMatch());
  psi_proto::ServerSetup empty_setup;
  empty_setup.mutable_raw();
  ASSERT_TRUE(p384_match->AddSetupBytes(empty_setup.SerializeAsString()).ok());
  ASSERT_TRUE(p384_match->SealSetup().ok());
  psi_proto::Response p256_response;
  p256_response.add_encrypted_elements(request.encrypted_elements(0));
  EXPECT_EQ(
      p384_match->MatchResponsePiece(p256_response.SerializeAsString()).code(),
      absl::StatusCode::kInvalidArgument);
}

TEST(SuiteMismatch, P384ElementsRefusedByP256Match) {
  PSI_ASSERT_OK_AND_ASSIGN(
      auto p384_server,
      PsiServer::CreateWithNewKey(true, CipherSuite::kP384SswuRo));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto setup, p384_server->CreateSetupMessage(0, -1, Elements("E", 4),
                                                  DataStructure::Raw));
  ASSERT_EQ(setup.raw().encrypted_elements(0).size(), 49u);

  PSI_ASSERT_OK_AND_ASSIGN(auto p256_client, PsiClient::CreateWithNewKey(true));
  PSI_ASSERT_OK_AND_ASSIGN(auto p256_match, p256_client->CreateMatch());
  EXPECT_EQ(p256_match->max_element_bytes(), 33u);
  absl::Status status = p256_match->AddSetupBytes(setup.SerializeAsString());
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("33-byte maximum"), absl::string_view::npos)
      << status;

  PSI_ASSERT_OK_AND_ASSIGN(
      auto p384_client,
      PsiClient::CreateWithNewKey(true, CipherSuite::kP384SswuRo));
  PSI_ASSERT_OK_AND_ASSIGN(auto p384_match, p384_client->CreateMatch());
  psi_proto::ServerSetup over;
  over.mutable_raw()->add_encrypted_elements(std::string(50, '\x02'));
  status = p384_match->AddSetupBytes(over.SerializeAsString());
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_NE(status.message().find("49-byte maximum"), absl::string_view::npos)
      << status;
}

// Suite 0 through the new parameter is the library's default cipher.
TEST(DefaultSuite, SuiteZeroMatchesDefaultFactories) {
  const std::string server_key(32, '\x11');
  const std::string client_key(32, '\x22');
  const std::vector<std::string> inputs = Elements("Element ", 32);
  PSI_ASSERT_OK_AND_ASSIGN(auto server_default,
                           PsiServer::CreateFromKey(server_key, true));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto server_zero,
      PsiServer::CreateFromKey(server_key, true, CipherSuite::kP256Sha256));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto setup_default,
      server_default->CreateSetupMessage(0, -1, inputs, DataStructure::Raw));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto setup_zero,
      server_zero->CreateSetupMessage(0, -1, inputs, DataStructure::Raw));
  EXPECT_EQ(setup_default.SerializeAsString(), setup_zero.SerializeAsString());

  // SHA256 try-and-increment and SSWU map the same input to different points.
  PSI_ASSERT_OK_AND_ASSIGN(
      auto server_sswu,
      PsiServer::CreateFromKey(server_key, true, CipherSuite::kP256SswuRo));
  PSI_ASSERT_OK_AND_ASSIGN(
      auto setup_sswu,
      server_sswu->CreateSetupMessage(0, -1, inputs, DataStructure::Raw));
  EXPECT_NE(setup_default.SerializeAsString(), setup_sswu.SerializeAsString());
}

}  // namespace
}  // namespace private_set_intersection
