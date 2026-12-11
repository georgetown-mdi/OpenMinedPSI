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

#include "private_set_intersection/cpp/psi_server.h"

#include <utility>
#include <vector>

#include "absl/memory/memory.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "private_set_intersection/cpp/datastructure/bloom_filter.h"
#include "private_set_intersection/cpp/datastructure/gcs.h"
#include "private_set_intersection/cpp/datastructure/raw.h"
#include "private_set_intersection/cpp/parallel_ec.h"
#include "private_set_intersection/cpp/progress.h"
#include "private_set_intersection/cpp/stage_profile.h"
#include "private_set_intersection/proto/psi.pb.h"

namespace private_set_intersection {

using stage_profile::Mark;

/**
 * @brief Construct a new Psi Server:: Psi Server object
 *
 * @param ec_cipher A unique pointer to a commutative , which is used for
 * encryption and decryption in the Private Set Intersection (PSI) protocol.
 * @param reveal_intersection A boolean value indicating whether the
 * intersection of the two sets should be revealed after the PSI protocol is
 * completed.
 */
PsiServer::PsiServer(std::unique_ptr<CommutativeCipher> ec_cipher,
                     bool reveal_intersection)
    : ec_cipher_(std::move(ec_cipher)),
      reveal_intersection(reveal_intersection) {}

/**
 * @brief Creates a new instance of the PsiServer class with a new key pair for
 * encryption and decryption using a commutative cipher.
 *
 * @param reveal_intersection A boolean indicating whether the client wants to
 * learn the intersection values or only its size (cardinality).
 * @param suite The group and hash-to-group of the cipher.
 * @return StatusOr<std::unique_ptr<PsiServer>>
 */
StatusOr<std::unique_ptr<PsiServer>> PsiServer::CreateWithNewKey(
    bool reveal_intersection, CipherSuite suite) {
  ASSIGN_OR_RETURN(auto ec_cipher, CreateCipherWithNewKey(suite));
  return absl::WrapUnique(
      new PsiServer(std::move(ec_cipher), reveal_intersection));
}

/**
 * @brief Creates a new PsiServer instance using an EC cipher created from the
 * provided key.
 *
 * @param key_bytes The bytes representing the key for the EC cipher.
 * @param reveal_intersection A boolean flag indicating whether the intersection
 * should be revealed.
 * @param suite The group and hash-to-group of the cipher.
 * @return StatusOr<std::unique_ptr<PsiServer>>
 */
StatusOr<std::unique_ptr<PsiServer>> PsiServer::CreateFromKey(
    const std::string& key_bytes, bool reveal_intersection, CipherSuite suite) {
  ASSIGN_OR_RETURN(auto ec_cipher, CreateCipherFromKey(suite, key_bytes));
  return absl::WrapUnique(
      new PsiServer(std::move(ec_cipher), reveal_intersection));
}

/**
 * @brief Create a server setup message containing the chosen data structure,
 * based on the provided parameters.
 *
 * @param fpr A double representing the false positive rate of the chosen data
 * structure (This is ignored for the `Raw` datastructure)
 * @param num_client_inputs The number of client inputs to the PSI protocol
 * @param inputs The server inputs to the PSI protocol
 * @param ds A datastructure enum indicating the type of data structure to use
 * for the PSI protocol
 * @return StatusOr<psi_proto::ServerSetup>
 */
StatusOr<psi_proto::ServerSetup> PsiServer::CreateSetupMessage(
    double fpr, int64_t num_client_inputs, absl::Span<const std::string> inputs,
    DataStructure ds, std::vector<std::size_t>* sorting_permutation,
    int32_t* progress) const {
  auto num_inputs = static_cast<int64_t>(inputs.size());
  // Correct fpr to account for multiple client queries.
  double corrected_fpr = fpr / num_client_inputs;
  ResetProgress(progress);
  std::vector<std::string> encrypted;
#if defined(PSI_ENABLE_THREADS) && !defined(__EMSCRIPTEN__)
  if (absl::Status status =
          EncryptElements(ec_cipher_.get(), inputs, &encrypted, progress);
      !status.ok()) {
    return status;
  }
#else
  encrypted.reserve(num_inputs);
  ProgressCounter counter(progress);
  for (int i = 0; i < num_inputs; i++) {
    ASSIGN_OR_RETURN(std::string encrypted_element,
                     ec_cipher_->Encrypt(inputs[i]));
    encrypted.push_back(encrypted_element);
    counter.Increment();
  }
#endif
  Mark(stage_profile::kLoop);

  switch (ds) {
    case DataStructure::Gcs: {
      // Create a GCS and insert elements into it.
      ASSIGN_OR_RETURN(auto container,
                       GCS::Create(corrected_fpr, num_client_inputs,
                                   absl::MakeConstSpan(encrypted)));
      Mark(stage_profile::kContainer);

      // Return the GCS as a Protobuf
      psi_proto::ServerSetup setup = container->ToProtobuf();
      Mark(stage_profile::kProto);
      return setup;
    }
    case DataStructure::BloomFilter: {
      // Create a Bloom Filter and insert elements into it.
      ASSIGN_OR_RETURN(auto container,
                       BloomFilter::Create(corrected_fpr, num_client_inputs,
                                           absl::MakeConstSpan(encrypted)));
      Mark(stage_profile::kContainer);

      // Return the Bloom Filter as a Protobuf
      psi_proto::ServerSetup setup = container->ToProtobuf();
      Mark(stage_profile::kProto);
      return setup;
    }
    case DataStructure::Raw: {
      // Create a Raw container and insert elements into it.
      ASSIGN_OR_RETURN(auto container,
                       Raw::Create(std::move(encrypted), sorting_permutation));
      Mark(stage_profile::kContainer);

      // Return the Raw container as a Protobuf
      psi_proto::ServerSetup setup = container->ToProtobuf();
      Mark(stage_profile::kProto);
      container.reset();
      Mark(stage_profile::kCleanup);
      return setup;
    }
    default:
      return absl::InvalidArgumentError("Impossible");
  }
}

/**
 * @brief Processes a client's request by re-encrypting the request's elements
 * and creating a response
 *
 * @param client_request The request containing the elements to re-encrypt
 * @return StatusOr<psi_proto::Response>
 */
StatusOr<psi_proto::Response> PsiServer::ProcessRequest(
    const psi_proto::Request& client_request, int32_t* progress) const {
  if (!client_request.IsInitialized()) {
    return absl::InvalidArgumentError("`client_request` is corrupt!");
  }

  if (client_request.reveal_intersection() != reveal_intersection) {
    return absl::InvalidArgumentError(
        absl::StrCat("Client expects `reveal_intersection` = ",
                     client_request.reveal_intersection(),
                     ", but it is actually ", reveal_intersection));
  }

  // Re-encrypt elements.
  const auto& encrypted_elements = client_request.encrypted_elements();
  [[maybe_unused]] const std::int64_t num_client_elements =
      static_cast<std::int64_t>(encrypted_elements.size());

  // Create the response
  psi_proto::Response response;

  // Re-encrypt the request's elements and add to the response
  ResetProgress(progress);
#if defined(PSI_ENABLE_THREADS) && !defined(__EMSCRIPTEN__)
  {
    std::vector<std::string> request_elements(encrypted_elements.begin(),
                                              encrypted_elements.end());
    Mark(stage_profile::kProto);
    std::vector<std::string> reencrypted;
    if (absl::Status status = ReEncryptElements(
            ec_cipher_.get(), request_elements, &reencrypted, progress);
        !status.ok()) {
      return status;
    }
    Mark(stage_profile::kLoop);
    for (std::string& element : reencrypted) {
      response.add_encrypted_elements(std::move(element));
    }
    Mark(stage_profile::kProto);
  }
  Mark(stage_profile::kCleanup);
#else
  ProgressCounter counter(progress);
  for (int i = 0; i < num_client_elements; i++) {
    ASSIGN_OR_RETURN(std::string encrypted,
                     ec_cipher_->ReEncrypt(encrypted_elements[i]));
    response.add_encrypted_elements(encrypted);
    Mark(stage_profile::kProto);
    counter.Increment();
  }
  Mark(stage_profile::kLoop);
#endif

  // sort the resulting ciphertexts if we want to hide the intersection from the
  // client.
  if (!reveal_intersection) {
    // Get mutable reference to encrypted_elements array and sort it.
    auto& elements = *(response.mutable_encrypted_elements());
    std::sort(elements.begin(), elements.end());
    Mark(stage_profile::kContainer);
  }
  return response;
}

/**
 * @brief Get the server's private key
 *
 * @return The private key, left-padded with zeros to the suite's key length
 */
std::string PsiServer::GetPrivateKeyBytes() const {
  return ec_cipher_->GetPrivateKeyBytes();
}

}  // namespace private_set_intersection
