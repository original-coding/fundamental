#include "frp_common.hpp"

#include "fundamental/algorithm/hash.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>

namespace network::proxy
{

std::string frp_generate_uuid() {
    return Fundamental::to_string(Fundamental::GenerateUUID());
}

std::string frp_generate_server_nonce() {
    return frp_generate_uuid();
}

std::string frp_hmac_sha256_hex(std::string_view secret, std::string_view payload) {
    unsigned int out_len = 0;
    unsigned char out[EVP_MAX_MD_SIZE];
    HMAC(EVP_sha256(),
         secret.data(),
         static_cast<int>(secret.size()),
         reinterpret_cast<const unsigned char*>(payload.data()),
         payload.size(),
         out,
         &out_len);
    return Fundamental::Utils::BufferToHex(out, out_len);
}

std::uint32_t frp_stable_id32(std::string_view input, std::uint64_t seed) {
    const auto hash = Fundamental::Hash64(input.data(), input.size(), seed);
    auto id = static_cast<std::uint32_t>(hash & 0xFFFFFFFFu);
    return id == 0 ? 1u : id;
}

} // namespace network::proxy
