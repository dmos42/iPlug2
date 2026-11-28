/*
 ==============================================================================

 This file is part of the iPlug 2 library. Copyright (C) the iPlug 2 developers.

 See LICENSE.txt for  more info.

 ==============================================================================
*/

/**
 * @file
 * @brief Parser for the XSETTINGS root-window property (VoLum Linux port).
 *
 * Fractional-scaling desktops drive X11 clients through XWayland, and the X
 * server does not scale what a client draws: an editor built at 96 dpi renders
 * small and the compositor stretches the surface, which is the blur seen on a
 * 125 % or 150 % desktop. The desktop's answer for X11 clients is the
 * `_XSETTINGS_SETTINGS` property on the root window, whose `Xft.dpi` setting
 * is what GDK reads to pick its scale (96 = 100 %, 144 = 150 %).
 *
 * The parser is a pure function over the property's bytes so it can be unit
 * tested without a display (volum-xsettings-check in the VoLum repo). The wire
 * format is the one xsettingsd and mutter write: a 12-byte header (byte order,
 * 3 pad, serial, n-settings), then per setting: type (1), pad (1), name length
 * (2, int16), the name bytes padded to a multiple of 4 (no terminator), a
 * 4-byte change serial, and the value - 4 bytes for an integer, or a 4-byte
 * length, the bytes and their padding for a string.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace XSettings
{

/** Little-endian uint32 read, the format every known producer writes. */
inline uint32_t ReadLE32(const uint8_t* p)
{
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

inline uint32_t ReadBE32(const uint8_t* p)
{
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

/** Bytes of padding that follow a name or string value of this length. */
inline size_t Padding4(size_t len)
{
  return (4 - (len % 4)) % 4;
}

/** Extract `Xft.dpi` (an integer setting) from a `_XSETTINGS_SETTINGS` blob.
 * @return the dpi, or 0 when the blob is malformed or does not carry it. */
inline int ParseXftDpi(const uint8_t* data, size_t size)
{
  if (!data || size < 12)
    return 0;

  const bool littleEndian = data[0] == 0; // 0 = LSBFirst, 1 = MSBFirst
  auto read32 = [littleEndian](const uint8_t* p) { return littleEndian ? ReadLE32(p) : ReadBE32(p); };

  const size_t nSettings = read32(data + 8);
  const uint8_t* p = data + 12;
  const uint8_t* end = data + size;

  for (size_t i = 0; i < nSettings; ++i)
  {
    if (p + 4 > end)
      break;

    const int type = p[0];
    const size_t nameLen = static_cast<size_t>(p[2]) | (static_cast<size_t>(p[3]) << 8);
    p += 4;

    if (p + nameLen + Padding4(nameLen) + 4 > end)
      break;

    const uint8_t* name = p;
    p += nameLen + Padding4(nameLen);
    p += 4; // last-change serial

    if (type == 0) // integer
    {
      if (p + 4 > end)
        break;

      const int value = static_cast<int>(read32(p));
      p += 4;

      if (nameLen == 7 && memcmp(name, "Xft.dpi", 7) == 0)
        return value;
    }
    else if (type == 1) // string
    {
      if (p + 4 > end)
        break;

      const size_t len = read32(p);
      p += 4;

      if (p + len + Padding4(len) > end)
        break;

      p += len + Padding4(len);
    }
    else
    {
      break; // colour or unknown: not worth desyncing over
    }
  }

  return 0;
}

} // namespace XSettings
