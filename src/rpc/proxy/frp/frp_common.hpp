#pragma once

#include "fundamental/basic/uuid_utils.hpp"
#include "fundamental/basic/utils.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace network::proxy
{

std::string frp_generate_uuid();
std::string frp_generate_server_nonce();
std::string frp_hmac_sha256_hex(std::string_view secret, std::string_view payload);

/// 跨平台稳定的 32 位 ID（wyhash）。KCP conv、P2P punch tag 等字段必须由两端
/// 独立计算出相同值；std::hash 的实现由标准库决定（Android libc++ 与 Linux
/// libstdc++ 结果不同），不能用于跨端协议字段。
std::uint32_t frp_stable_id32(std::string_view input, std::uint64_t seed = 0);

} // namespace network::proxy
