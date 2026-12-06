/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2022 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */
#pragma once

#include <Carbon/Carbon.h>
#include <memory>
#include <dispatch/dispatch.h>
#include <pthread.h>

using CFDeallocator = decltype(&CFRelease);
using AutoCFArray = std::unique_ptr<const __CFArray, CFDeallocator>;
using AutoCFDictionary = std::unique_ptr<const __CFDictionary, CFDeallocator>;
using AutoTISInputSourceRef = std::unique_ptr<__TISInputSource, CFDeallocator>;

// HIToolbox requires TIS calls from GUI processes to run on the main thread.
template <typename Function> void onTisMainThread(Function function)
{
  if (pthread_main_np()) {
    function();
    return;
  }
  dispatch_sync_f(dispatch_get_main_queue(), &function, [](void *context) {
    (*static_cast<Function *>(context))();
  });
}
