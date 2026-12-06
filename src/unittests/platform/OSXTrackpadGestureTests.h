/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "base/Log.h"

#include <QTest>

class OSXTrackpadGestureTests : public QObject
{
  Q_OBJECT
private Q_SLOTS:
  void trackpadScrollsAreForwarded_data();
  void trackpadScrollsAreForwarded();
  void forwardedScrollKeepsItsPhases();
  void scaleScrollInvertsAndScales();
  void gesturesAreSelected_data();
  void gesturesAreSelected();

private:
  Log m_log;
};
