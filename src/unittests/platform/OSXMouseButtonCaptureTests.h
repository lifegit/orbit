/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include <QTest>

class OSXMouseButtonCaptureTests : public QObject
{
  Q_OBJECT
private Q_SLOTS:
  void releaseAfterLeaving_data();
  void releaseAfterLeaving();
  void remoteClickStaysCaptured();
  void releaseMatchesItsOwnButton();
  void cancelKeyDoesNotForgetPress();
};
