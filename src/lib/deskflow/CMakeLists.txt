# SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
# SPDX-FileCopyrightText: (C) 2024 - 2026 Chris Rizzitello <sithlord48@gmail.com>
# SPDX-FileCopyrightText: (C) 2012 - 2025 Symless Ltd
# SPDX-FileCopyrightText: (C) 2009 - 2012 Nick Bolton
# SPDX-License-Identifier: MIT

set(lib_name app)

# arch
if(WIN32)
  set(PLATFORM_CODE
    win32/AppUtilWindows.cpp
    win32/AppUtilWindows.h
  )
elseif(UNIX)
  set(PLATFORM_CODE
    unix/AppUtilUnix.cpp
    unix/AppUtilUnix.h
    unix/DeskflowXkbKeyboard.cpp
    unix/DeskflowXkbKeyboard.h
    unix/ISO639Table.h
    unix/XkbLayoutsParser.cpp
    unix/XkbLayoutsParser.h
  )
endif()

add_library(${lib_name} STATIC ${PLATFORM_CODE}
  App.cpp
  App.h
  AppUtil.cpp
  AppUtil.h
  Chunk.cpp
  Chunk.h
  ClientApp.cpp
  ClientApp.h
  ClipboardTypes.h
  Clipboard.cpp
  Clipboard.h
  ClipboardChunk.cpp
  FileDrag.cpp
  ScreenUnlock.cpp
  ScreenUnlock.h
  FileDrag.h
  FileDragReceiver.cpp
  FileDragReceiver.h
  FileDragSender.cpp
  FileDragSender.h
  ClipboardChunk.h
  Computer.cpp
  Computer.h
  DeskflowException.cpp
  DeskflowException.h
  DisplayException.cpp
  DisplayException.h
  DisplayInvalidException.h
  IApp.h
  IClient.h
  IClipboard.cpp
  IClipboard.h
  IComputer.h
  IKeyState.cpp
  IKeyState.h
  IPlatformComputer.h
  IPrimaryComputer.cpp
  IPrimaryComputer.h
  IScreenSaver.h
  ISecondaryComputer.h
  KeyTypes.cpp
  KeyTypes.h
  KeyMap.cpp
  KeyMap.h
  KeyState.cpp
  KeyState.h
  MouseTypes.h
  OptionTypes.h
  PacketStreamFilter.cpp
  PacketStreamFilter.h
  PlatformComputer.cpp
  PlatformComputer.h
  ProtocolTypes.cpp
  ProtocolTypes.h
  ProtocolUtil.cpp
  ProtocolUtil.h
  ServerApp.cpp
  ServerApp.h
  StreamChunker.cpp
  StreamChunker.h
  ZstdCodec.cpp
  ZstdCodec.h
  KeyboardLayoutManager.cpp
  KeyboardLayoutManager.h
  ipc/IpcServer.cpp
  ipc/IpcServer.h
  ipc/DaemonIpcServer.cpp
  ipc/DaemonIpcServer.h
  ipc/CoreIpc.cpp
  ipc/CoreIpc.h
  ipc/CoreIpcServer.cpp
  ipc/CoreIpcServer.h
)

target_link_libraries(${lib_name}
  PUBLIC
    common
    Qt6::Network
  PRIVATE
    platform
)

find_path(ZSTD_INCLUDE_DIR zstd.h
  HINTS /opt/homebrew/opt/zstd/include /usr/local/opt/zstd/include
)
find_library(ZSTD_LIBRARY
  NAMES libzstd.a zstd
  HINTS /opt/homebrew/opt/zstd/lib /usr/local/opt/zstd/lib
)
if(ZSTD_INCLUDE_DIR AND ZSTD_LIBRARY)
  target_include_directories(${lib_name} PUBLIC ${ZSTD_INCLUDE_DIR})
  target_link_libraries(${lib_name} PUBLIC ${ZSTD_LIBRARY})
  target_compile_definitions(${lib_name} PUBLIC HAVE_ZSTD=1)
endif()

if(UNIX AND NOT APPLE)
  target_link_libraries(${lib_name} PRIVATE server)
endif()
