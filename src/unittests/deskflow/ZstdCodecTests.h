/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Orbit Contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "base/Log.h"

#include <QTest>

class ZstdCodecTests : public QObject
{
  Q_OBJECT
private Q_SLOTS:
  void initTestCase();
  void availableAndProtocolVersion();
  void selectLevelForSizeTiers();
  void compressAndDecompressRoundTrip();
  void incompressiblePayloadSkipped();
  void decompressRejectsOversizedAndCorrupt();
  void clipboardWirePackAndUnpack();

private:
  Log m_log;
};
