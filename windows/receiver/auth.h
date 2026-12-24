#pragma once
#include <windows.h>
#include <bcrypt.h>

#include <cstdint>
#include <string>
#include <vector>

namespace ssr {

inline std::vector<uint8_t> randomNonce(size_t len = 32) {
  std::vector<uint8_t> out(len, 0);
  BCryptGenRandom(nullptr, out.data(), ULONG(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  return out;
}

inline std::vector<uint8_t> hmacSha256(const std::string& key, const std::vector<uint8_t>& msg) {
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  std::vector<uint8_t> out(32, 0);
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0)
    return {};
  DWORD objLen = 0, cb = 0;
  BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cb, 0);
  std::vector<uint8_t> obj(objLen);
  if (BCryptCreateHash(alg, &hash, obj.data(), objLen,
                       reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())), ULONG(key.size()), 0) == 0) {
    BCryptHashData(hash, const_cast<PUCHAR>(msg.data()), ULONG(msg.size()), 0);
    BCryptFinishHash(hash, out.data(), ULONG(out.size()), 0);
    BCryptDestroyHash(hash);
  } else {
    out.clear();
  }
  BCryptCloseAlgorithmProvider(alg, 0);
  return out;
}

inline bool constantTimeEqual(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
  if (a.size() != b.size() || a.empty()) return false;
  uint8_t diff = 0;
  for (size_t i = 0; i < a.size(); ++i) diff |= uint8_t(a[i] ^ b[i]);
  return diff == 0;
}

}  // namespace ssr
