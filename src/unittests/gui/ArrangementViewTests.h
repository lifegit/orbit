/*
 * Orbit -- keyboard, mouse and trackpad sharing between Macs
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include <QTest>

class ArrangementViewTests : public QObject
{
  Q_OBJECT
private Q_SLOTS:
  void dragToEmptyCellMoves();
  void dragOntoComputerSwaps();
  void clickSelects();
  void smallDragIsAClick();
};
