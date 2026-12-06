/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Orbit Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "deskflow/ZstdCodec.h"

#ifdef HAVE_ZSTD
#include <zstd.h>
#endif

namespace deskflow::zstd {

bool isAvailable()
{
#ifdef HAVE_ZSTD
  return true;
#else
  return false;
#endif
}

int selectLevelForSize(uint64_t totalSize, uint64_t minSize, uint64_t mediumMaxSize)
{
  if (totalSize < minSize) {
    return 0;
  }
  if (totalSize <= mediumMaxSize) {
    return kDefaultBalancedLevel;
  }
  return kDefaultFastLevel;
}

std::optional<std::string> tryCompress(std::string_view src, int level, double maxRatio)
{
#ifdef HAVE_ZSTD
  if (src.empty()) {
    return std::nullopt;
  }

  const size_t bound = ZSTD_compressBound(src.size());
  std::string out(bound, '\0');
  const size_t written = ZSTD_compress(out.data(), out.size(), src.data(), src.size(), level);
  if (ZSTD_isError(written)) {
    return std::nullopt;
  }

  if (static_cast<double>(written) >= static_cast<double>(src.size()) * maxRatio) {
    return std::nullopt;
  }

  out.resize(written);
  return out;
#else
  (void)src;
  (void)level;
  (void)maxRatio;
  return std::nullopt;
#endif
}

std::optional<std::string> decompress(std::string_view src, size_t maxOutputSize)
{
#ifdef HAVE_ZSTD
  if (src.empty()) {
    return std::nullopt;
  }

  const unsigned long long contentSize = ZSTD_getFrameContentSize(src.data(), src.size());
  if (contentSize == ZSTD_CONTENTSIZE_ERROR || contentSize == ZSTD_CONTENTSIZE_UNKNOWN) {
    return std::nullopt;
  }
  if (contentSize > maxOutputSize) {
    return std::nullopt;
  }

  std::string out(static_cast<size_t>(contentSize), '\0');
  const size_t written = ZSTD_decompress(out.data(), out.size(), src.data(), src.size());
  if (ZSTD_isError(written) || written != out.size()) {
    return std::nullopt;
  }
  return out;
#else
  (void)src;
  (void)maxOutputSize;
  return std::nullopt;
#endif
}

std::string packClipboardWire(const std::string &marshalled, bool enableZstd)
{
  static constexpr uint64_t kMinCompressBytes = 16 * 1024;
  static constexpr uint64_t kMediumClipboardBytes = 8 * 1024 * 1024;
  if (!enableZstd) {
    return marshalled;
  }
  const int level = selectLevelForSize(marshalled.size(), kMinCompressBytes, kMediumClipboardBytes);
  if (level <= 0) {
    return marshalled;
  }
  if (auto compressed = tryCompress(marshalled, level, 0.90)) {
    std::string wrapped;
    wrapped.reserve(4 + compressed->size());
    wrapped.append("ZSTD", 4);
    wrapped.append(*compressed);
    return wrapped;
  }
  return marshalled;
}

std::optional<std::string> unpackClipboardWire(std::string_view wire, size_t maxOutputSize)
{
  if (wire.size() > 4 && wire.substr(0, 4) == "ZSTD") {
    return decompress(wire.substr(4), maxOutputSize);
  }
  return std::string(wire);
}

} // namespace deskflow::zstd
