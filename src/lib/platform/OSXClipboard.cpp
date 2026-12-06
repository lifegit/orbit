/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2012 - 2016 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2004 Chris Schoeneman
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "platform/OSXClipboard.h"

#include "arch/ArchException.h"
#include "base/Log.h"
#include "platform/OSXClipboardBMPConverter.h"
#include "platform/OSXClipboardHTMLConverter.h"
#include "platform/OSXClipboardTextConverter.h"
#include "platform/OSXClipboardUTF16Converter.h"
#include "platform/OSXClipboardUTF8Converter.h"

#include <climits>

namespace {

//! Lossless byte-for-byte passthrough converter for raw image flavors (public.png / public.tiff).
class OSXClipboardRawConverter final : public IOSXClipboardConverter
{
public:
  OSXClipboardRawConverter(IClipboard::Format format, CFStringRef osxFormat)
      : m_format(format),
        m_osxFormat(osxFormat)
  {
  }

  IClipboard::Format getFormat() const override
  {
    return m_format;
  }

  CFStringRef getOSXFormat() const override
  {
    return m_osxFormat;
  }

  std::string fromIClipboard(const std::string &data) const override
  {
    return data;
  }

  std::string toIClipboard(const std::string &data) const override
  {
    return data;
  }

private:
  IClipboard::Format m_format;
  CFStringRef m_osxFormat;
};

bool hasExplicitFlavor(PasteboardRef pboard, PasteboardItemID item, CFStringRef target)
{
  CFArrayRef flavors = nullptr;
  if (PasteboardCopyItemFlavors(pboard, item, &flavors) != noErr || flavors == nullptr) {
    return false;
  }
  bool found = false;
  const CFIndex flavorCount = CFArrayGetCount(flavors);
  for (CFIndex i = 0; i < flavorCount; ++i) {
    const auto flavor = static_cast<CFStringRef>(CFArrayGetValueAtIndex(flavors, i));
    if (CFEqual(flavor, target)) {
      found = true;
      break;
    }
  }
  CFRelease(flavors);
  return found;
}

bool isImageFormat(IClipboard::Format format)
{
  return format == IClipboard::Format::Bitmap || format == IClipboard::Format::Png ||
         format == IClipboard::Format::Tiff;
}

} // namespace

//
// OSXClipboard
//

OSXClipboard::OSXClipboard(CFStringRef name) : m_time(0), m_pboard(nullptr)
{
  m_converters.push_back(new OSXClipboardHTMLConverter);
  m_converters.push_back(new OSXClipboardRawConverter(IClipboard::Format::Png, CFSTR("public.png")));
  m_converters.push_back(new OSXClipboardRawConverter(IClipboard::Format::Tiff, CFSTR("public.tiff")));
  m_converters.push_back(new OSXClipboardBMPConverter);
  m_converters.push_back(new OSXClipboardUTF8Converter);
  m_converters.push_back(new OSXClipboardUTF16Converter);
  m_converters.push_back(new OSXClipboardTextConverter);

  OSStatus createErr = PasteboardCreate(name, &m_pboard);
  if (createErr != noErr) {
    LOG_WARN("failed to create clipboard reference: error %i", createErr);
    LOG_ERR("unable to connect to pasteboard, clipboard sharing disabled", createErr);
    m_pboard = nullptr;
    return;
  }

  PasteboardSynchronize(m_pboard);
}

OSXClipboard::~OSXClipboard()
{
  clearConverters();
  if (m_pboard != nullptr)
    CFRelease(m_pboard);
}

bool OSXClipboard::empty()
{
  LOG_DEBUG("emptying clipboard");
  if (m_pboard == nullptr)
    return false;

  OSStatus err = PasteboardClear(m_pboard);
  if (err != noErr) {
    LOG_WARN("failed to clear clipboard: error %i", err);
    return false;
  }

  return true;
}

bool OSXClipboard::synchronize()
{
  if (m_pboard == nullptr)
    return false;

  PasteboardSyncFlags flags = PasteboardSynchronize(m_pboard);
  LOG_VERBOSE("flags: %x", flags);

  if (flags & kPasteboardModified) {
    return true;
  }
  return false;
}

void OSXClipboard::add(Format format, const std::string &data)
{
  if (m_pboard == nullptr)
    return;

  LOG_DEBUG("add %d bytes to clipboard format: %d", data.size(), format);
  if (format == IClipboard::Format::Text) {
    LOG_DEBUG("format of data to be added to clipboard was kText");
  } else if (format == IClipboard::Format::Bitmap) {
    LOG_DEBUG("format of data to be added to clipboard was kBitmap");
  } else if (format == IClipboard::Format::HTML) {
    LOG_DEBUG("format of data to be added to clipboard was kHTML");
  }

  for (ConverterList::const_iterator index = m_converters.begin(); index != m_converters.end(); ++index) {

    IOSXClipboardConverter *converter = *index;

    // skip converters for other formats
    if (converter->getFormat() == format) {
      std::string osXData = converter->fromIClipboard(data);
      CFStringRef flavorType = converter->getOSXFormat();
      CFDataRef dataRef = CFDataCreate(kCFAllocatorDefault, (uint8_t *)osXData.data(), osXData.size());
      PasteboardItemID itemID = 0;

      if (dataRef) {
        PasteboardPutItemFlavor(m_pboard, itemID, flavorType, dataRef, kPasteboardFlavorNoFlags);

        CFRelease(dataRef);
        LOG_DEBUG("added %d bytes to clipboard format: %d", data.size(), format);
      }
    }
  }
}

bool OSXClipboard::open(Time time) const
{
  if (m_pboard == nullptr)
    return false;

  LOG_DEBUG("opening clipboard");
  m_time = time;
  return true;
}

void OSXClipboard::close() const
{
  LOG_DEBUG("closing clipboard");
  /* not needed */
}

IClipboard::Time OSXClipboard::getTime() const
{
  return m_time;
}

bool OSXClipboard::has(Format format) const
{
  const auto policy = readPolicy();
  if (policy == ReadPolicy::None || (policy == ReadPolicy::ImageOnly && !isImageFormat(format)))
    return false;

  PasteboardItemID item;
  PasteboardGetItemIdentifier(m_pboard, (CFIndex)1, &item);

  // Prefer lossless raw public.png / public.tiff over synthesized com.microsoft.bmp
  // so macOS never re-encodes the image or sends duplicate image formats.
  if (format == Format::Bitmap &&
      (hasExplicitFlavor(m_pboard, item, CFSTR("public.png")) ||
       hasExplicitFlavor(m_pboard, item, CFSTR("public.tiff")))) {
    return false;
  }

  for (ConverterList::const_iterator index = m_converters.begin(); index != m_converters.end(); ++index) {
    IOSXClipboardConverter *converter = *index;
    if (converter->getFormat() == format) {
      CFStringRef type = converter->getOSXFormat();
      if (format == Format::Png || format == Format::Tiff) {
        if (hasExplicitFlavor(m_pboard, item, type)) {
          return true;
        }
        continue;
      }

      PasteboardFlavorFlags flags;
      if (PasteboardGetItemFlavorFlags(m_pboard, item, type, &flags) == noErr) {
        return true;
      }
    }
  }

  return false;
}

std::string OSXClipboard::get(Format format) const
{
  CFStringRef type;
  PasteboardItemID item;
  std::string result;

  const auto policy = readPolicy();
  if (policy == ReadPolicy::None || (policy == ReadPolicy::ImageOnly && !isImageFormat(format)))
    return result;

  PasteboardGetItemIdentifier(m_pboard, (CFIndex)1, &item);

  if (format == Format::Bitmap &&
      (hasExplicitFlavor(m_pboard, item, CFSTR("public.png")) ||
       hasExplicitFlavor(m_pboard, item, CFSTR("public.tiff")))) {
    return result;
  }

  // find the converter for the first clipboard format we can handle
  IOSXClipboardConverter *converter = nullptr;
  for (ConverterList::const_iterator index = m_converters.begin(); index != m_converters.end(); ++index) {
    converter = *index;
    type = converter->getOSXFormat();

    if (converter->getFormat() == format) {
      if (format == Format::Png || format == Format::Tiff) {
        if (hasExplicitFlavor(m_pboard, item, type)) {
          break;
        }
      } else {
        PasteboardFlavorFlags flags;
        if (PasteboardGetItemFlavorFlags(m_pboard, item, type, &flags) == noErr) {
          break;
        }
      }
    }
    converter = nullptr;
  }

  // if no converter then we don't recognize any formats
  if (converter == nullptr) {
    LOG_DEBUG("unable to find converter for data");
    return result;
  }

  // get the clipboard data.
  CFDataRef buffer = nullptr;
  try {
    OSStatus err = PasteboardCopyItemFlavorData(m_pboard, item, type, &buffer);

    if (err != noErr) {
      throw err;
    }

    result = std::string((char *)CFDataGetBytePtr(buffer), CFDataGetLength(buffer));
  } catch (OSStatus err) {
    LOG_DEBUG("exception thrown in OSXClipboard::get MacError (%d)", err);
  } catch (...) {
    LOG_DEBUG("unknown exception in OSXClipboard::get");
    RETHROW_THREADEXCEPTION
  }

  if (buffer != nullptr)
    CFRelease(buffer);

  return converter->toIClipboard(result);
}

bool OSXClipboard::canRead() const
{
  return readPolicy() != ReadPolicy::None;
}

OSXClipboard::ReadPolicy OSXClipboard::readPolicy() const
{
  if (m_pboard == nullptr)
    return ReadPolicy::None;

  // Inspect metadata only. A remote clipboard read can synchronously fetch data
  // through Handoff, blocking input on the event thread. File promises and
  // multi-file Finder copies use the drag-and-drop path instead.
  const CFStringRef alwaysIgnoredTypes[] = {
      CFSTR("com.apple.is-remote-clipboard"),
      kPasteboardTypeFileURLPromise,
      kPasteboardTypeFilePromiseContent,
      CFSTR("NSFilesPromisePboardType"),
  };
  const CFStringRef fileRefTypes[] = {
      CFSTR("public.file-url"),
      CFSTR("NSFilenamesPboardType"),
  };
  const CFStringRef explicitImageTypes[] = {
      CFSTR("public.tiff"),
      CFSTR("public.png"),
      CFSTR("com.microsoft.bmp"),
  };

  ItemCount count = 0;
  if (PasteboardGetItemCount(m_pboard, &count) != noErr || count == 0)
    return ReadPolicy::None;

  bool hasFileRef = false;
  bool hasExplicitImage = false;
  bool hasFileUrl = false;
  PasteboardItemID firstItem = nullptr;

  // Check every item: the file or remote marker need not be on the first one.
  for (CFIndex index = 1; index <= count; ++index) {
    PasteboardItemID item = nullptr;
    if (PasteboardGetItemIdentifier(m_pboard, index, &item) != noErr)
      return ReadPolicy::None;

    if (index == 1)
      firstItem = item;

    for (CFStringRef type : alwaysIgnoredTypes) {
      PasteboardFlavorFlags flags;
      if (PasteboardGetItemFlavorFlags(m_pboard, item, type, &flags) == noErr)
        return ReadPolicy::None;
    }

    for (CFStringRef type : fileRefTypes) {
      PasteboardFlavorFlags flags;
      if (PasteboardGetItemFlavorFlags(m_pboard, item, type, &flags) == noErr) {
        hasFileRef = true;
        if (CFEqual(type, CFSTR("public.file-url")))
          hasFileUrl = true;
      }
    }

    // Check only explicitly declared flavors (not synthesized conversions from
    // file icons like com.apple.icns) to detect apps such as WeChat that place
    // both an image and its local cache file URL on the pasteboard.
    if (index == 1 && count == 1) {
      CFArrayRef flavors = nullptr;
      if (PasteboardCopyItemFlavors(m_pboard, item, &flavors) == noErr && flavors != nullptr) {
        const CFIndex flavorCount = CFArrayGetCount(flavors);
        for (CFIndex f = 0; f < flavorCount && !hasExplicitImage; ++f) {
          const auto flavor = static_cast<CFStringRef>(CFArrayGetValueAtIndex(flavors, f));
          for (CFStringRef imgType : explicitImageTypes) {
            if (CFEqual(flavor, imgType)) {
              hasExplicitImage = true;
              break;
            }
          }
        }
        CFRelease(flavors);
      }
    }
  }

  if (!hasFileRef)
    return ReadPolicy::All;

  if (count != 1 || !hasExplicitImage || firstItem == nullptr)
    return ReadPolicy::None;

  // Skip cloud-backed and mounted volume paths so we never trigger remote
  // materialization when reading image data alongside a file URL.
  if (hasFileUrl) {
    CFDataRef urlData = nullptr;
    if (PasteboardCopyItemFlavorData(m_pboard, firstItem, CFSTR("public.file-url"), &urlData) == noErr &&
        urlData != nullptr) {
      CFURLRef url = CFURLCreateWithBytes(
          kCFAllocatorDefault, CFDataGetBytePtr(urlData), CFDataGetLength(urlData), kCFStringEncodingUTF8, nullptr
      );
      CFRelease(urlData);
      if (url != nullptr) {
        CFStringRef pathRef = CFURLCopyFileSystemPath(url, kCFURLPOSIXPathStyle);
        CFRelease(url);
        if (pathRef != nullptr) {
          char pathBuf[PATH_MAX];
          const bool gotPath = CFStringGetCString(pathRef, pathBuf, sizeof(pathBuf), kCFStringEncodingUTF8);
          CFRelease(pathRef);
          if (gotPath) {
            const std::string path(pathBuf);
            if (path.find("/Library/Mobile Documents/") != std::string::npos ||
                path.find("/Library/CloudStorage/") != std::string::npos || path.rfind("/Volumes/", 0) == 0) {
              return ReadPolicy::None;
            }
          }
        }
      }
    }
  }

  return ReadPolicy::ImageOnly;
}

void OSXClipboard::clearConverters()
{
  if (m_pboard == nullptr)
    return;

  for (ConverterList::iterator index = m_converters.begin(); index != m_converters.end(); ++index) {
    delete *index;
  }
  m_converters.clear();
}
