/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Orbit Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "ZstdCodecTests.h"

#include "deskflow/FileDrag.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/ZstdCodec.h"

#include <cstdint>
#include <string>

void ZstdCodecTests::initTestCase()
{
  m_log.setFilter(LogLevel::Level::Verbose);
}

void ZstdCodecTests::availableAndProtocolVersion()
{
  QVERIFY(deskflow::zstd::isAvailable());
  QCOMPARE(kProtocolMinorVersion, int16_t(16));
  QCOMPARE(deskflow::filedrag::kPrefetchLimitBytes, uint64_t(3) * 1024 * 1024);
}

void ZstdCodecTests::selectLevelForSizeTiers()
{
  using namespace deskflow::zstd;

  // Clipboard tiers: <16 KiB raw, 16 KiB..8 MiB level 3, >8 MiB level 1
  constexpr uint64_t kClipMin = 16 * 1024;
  constexpr uint64_t kClipMedMax = 8 * 1024 * 1024;
  QCOMPARE(selectLevelForSize(0, kClipMin, kClipMedMax), 0);
  QCOMPARE(selectLevelForSize(kClipMin - 1, kClipMin, kClipMedMax), 0);
  QCOMPARE(selectLevelForSize(kClipMin, kClipMin, kClipMedMax), kDefaultBalancedLevel);
  QCOMPARE(selectLevelForSize(kClipMedMax, kClipMin, kClipMedMax), kDefaultBalancedLevel);
  QCOMPARE(selectLevelForSize(kClipMedMax + 1, kClipMin, kClipMedMax), kDefaultFastLevel);

  // File drag tiers: <4 KiB raw, 4 KiB..16 MiB level 3, >16 MiB level 1
  constexpr uint64_t kFileMin = 4 * 1024;
  constexpr uint64_t kFileMedMax = 16 * 1024 * 1024;
  QCOMPARE(selectLevelForSize(kFileMin - 1, kFileMin, kFileMedMax), 0);
  QCOMPARE(selectLevelForSize(kFileMin, kFileMin, kFileMedMax), kDefaultBalancedLevel);
  QCOMPARE(selectLevelForSize(kFileMedMax, kFileMin, kFileMedMax), kDefaultBalancedLevel);
  QCOMPARE(selectLevelForSize(kFileMedMax + 1, kFileMin, kFileMedMax), kDefaultFastLevel);
}

void ZstdCodecTests::compressAndDecompressRoundTrip()
{
  using namespace deskflow::zstd;

  std::string payload;
  payload.reserve(64 * 1024);
  for (int i = 0; i < 2048; ++i) {
    payload += "Orbit Protocol 1.16 lossless Zstd test payload.\n";
  }

  const auto compressed = tryCompress(payload, kDefaultBalancedLevel);
  QVERIFY(compressed.has_value());
  QVERIFY(compressed->size() < payload.size() / 4);

  const auto restored = decompress(*compressed, payload.size());
  QVERIFY(restored.has_value());
  QCOMPARE(*restored, payload);

  const auto fastCompressed = tryCompress(payload, kDefaultFastLevel);
  QVERIFY(fastCompressed.has_value());
  const auto fastRestored = decompress(*fastCompressed, payload.size());
  QVERIFY(fastRestored.has_value());
  QCOMPARE(*fastRestored, payload);
}

void ZstdCodecTests::incompressiblePayloadSkipped()
{
  using namespace deskflow::zstd;

  // Deterministic pseudo-random bytes (xorshift64*) that cannot compress below 90%.
  std::string randomData(32 * 1024, '\0');
  uint64_t state = 0x9e3779b97f4a7c15ULL;
  for (size_t i = 0; i < randomData.size(); ++i) {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    randomData[i] = static_cast<char>((state * 0x2545F4914F6CDD1DULL) >> 56);
  }

  const auto compressed = tryCompress(randomData, kDefaultFastLevel, 0.90);
  QVERIFY(!compressed.has_value());
}

void ZstdCodecTests::decompressRejectsOversizedAndCorrupt()
{
  using namespace deskflow::zstd;

  const std::string payload(32 * 1024, 'A');
  const auto compressed = tryCompress(payload, kDefaultFastLevel);
  QVERIFY(compressed.has_value());

  // Enforce maxOutputSize
  QVERIFY(!decompress(*compressed, payload.size() - 1).has_value());

  // Corrupt magic / truncated frame
  std::string corrupt = *compressed;
  corrupt[0] ^= 0xFF;
  QVERIFY(!decompress(corrupt, payload.size()).has_value());

  std::string truncated = compressed->substr(0, compressed->size() / 2);
  QVERIFY(!decompress(truncated, payload.size()).has_value());
}

void ZstdCodecTests::clipboardWirePackAndUnpack()
{
  using namespace deskflow::zstd;

  // Small payload (< 16 KiB) must stay uncompressed even when enableZstd is true.
  const std::string smallPayload(4096, 'X');
  QCOMPARE(packClipboardWire(smallPayload, true), smallPayload);

  // Large compressible payload (>= 16 KiB) with enableZstd = false stays raw.
  const std::string largePayload(48 * 1024, 'Z');
  QCOMPARE(packClipboardWire(largePayload, false), largePayload);

  // Large compressible payload with enableZstd = true gets "ZSTD" header and round-trips.
  const std::string packed = packClipboardWire(largePayload, true);
  QVERIFY(packed.size() > 4);
  QCOMPARE(packed.substr(0, 4), std::string("ZSTD"));
  QVERIFY(packed.size() < largePayload.size());

  const auto unpacked = unpackClipboardWire(packed, largePayload.size());
  QVERIFY(unpacked.has_value());
  QCOMPARE(*unpacked, largePayload);

  // Raw wire without "ZSTD" prefix passes through unchanged.
  const auto rawPassThrough = unpackClipboardWire(smallPayload, smallPayload.size());
  QVERIFY(rawPassThrough.has_value());
  QCOMPARE(*rawPassThrough, smallPayload);

  // Oversized or corrupt "ZSTD"-prefixed wire fails cleanly.
  QVERIFY(!unpackClipboardWire(packed, largePayload.size() - 1).has_value());
  QVERIFY(!unpackClipboardWire("ZSTDnot-a-valid-frame", 1024).has_value());
}

QTEST_MAIN(ZstdCodecTests)
