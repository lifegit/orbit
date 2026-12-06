/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Orbit Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace deskflow::zstd {

//! Fast Zstd level for large payloads: prioritizes speed (~400+ MB/s).
inline constexpr int kDefaultFastLevel = 1;
//! Balanced Zstd level for medium payloads: higher ratio while staying fast.
inline constexpr int kDefaultBalancedLevel = 3;

//! Selects a Zstd compression level based on total uncompressed payload size.
//! Returns 0 when the payload is too small to benefit from compression.
int selectLevelForSize(uint64_t totalSize, uint64_t minSize, uint64_t mediumMaxSize);

//! True when built with libzstd support.
bool isAvailable();

//! Compresses \p src at \p level. Returns std::nullopt if Zstd is unavailable,
//! compression fails, or the output is not smaller than \p maxRatio * src.size().
std::optional<std::string>
tryCompress(std::string_view src, int level = kDefaultFastLevel, double maxRatio = 0.90);

//! Decompresses a single Zstd frame with a known content size <= \p maxOutputSize.
//! Returns std::nullopt on error or if the frame exceeds \p maxOutputSize.
std::optional<std::string> decompress(std::string_view src, size_t maxOutputSize);

//! Wraps a marshalled clipboard payload with a 4-byte "ZSTD" header + Zstd frame
//! when \p enableZstd is true, payload >= 16 KB, and compression saves >= 10%.
std::string packClipboardWire(const std::string &marshalled, bool enableZstd);

//! Unwraps a "ZSTD"-prefixed clipboard payload back to its original marshalled bytes.
//! Returns \p wire unchanged if not compressed, or std::nullopt if decompression fails.
std::optional<std::string> unpackClipboardWire(std::string_view wire, size_t maxOutputSize);

} // namespace deskflow::zstd
