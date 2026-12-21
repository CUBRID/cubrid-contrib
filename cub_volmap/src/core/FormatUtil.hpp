/*
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#ifndef CUB_VOLMAP_CORE_FORMAT_UTIL_HPP_
#define CUB_VOLMAP_CORE_FORMAT_UTIL_HPP_

#include <cstddef>
#include <cstdint>
#include <string>

#include "ondisk/CubridHeaders.hpp"

namespace cub_volmap
{
  namespace ansi
  {
    constexpr const char *kReset = "\033[0m";
    constexpr const char *kBold = "\033[1m";
    constexpr const char *kDim = "\033[2m";
    constexpr const char *kTagH = "\033[44;97;1m H \033[0m ";
    constexpr const char *kTagI = "\033[42;30;1m I \033[0m ";
    constexpr const char *kTagO = "\033[48;5;215;30;1m \xe2\x88\x9e \033[0m ";
    constexpr const char *kTagOAscii = "\033[48;5;215;30;1m O \033[0m ";
    constexpr const char *kTagOvf = "\033[48;5;215;30;1m \xc7\x92 \033[0m ";
    constexpr const char *kTagOvfAscii = "\033[48;5;215;30;1m v \033[0m ";

    inline const char *tagOos (bool ascii) noexcept { return ascii ? kTagOAscii : kTagO; }
    inline const char *tagOvf (bool ascii) noexcept { return ascii ? kTagOvfAscii : kTagOvf; }
    constexpr const char *kCursorSgr = "\033[48;5;208m\033[38;5;16m\033[1m";
  } // namespace ansi

  /* Raw 64-bit LOG_LSA unpacking and comparison. */
  class LsaUtil
  {
    public:
      static constexpr uint64_t kNull = ~static_cast<uint64_t> (0);

      static int64_t pageId (uint64_t raw) noexcept;
      static int offset (uint64_t raw) noexcept;
      static std::string toString (uint64_t raw);
      static int compare (uint64_t a, uint64_t b) noexcept;
      static uint64_t headerLsaForCache (const char *iopage) noexcept;
  };

  /* Human-readable byte formatting and JSON string escaping. */
  class FormatUtil
  {
    public:
      static std::string humanBytes (int64_t nbytes);
      static std::string jsonEscape (const std::string &in);
      static const char *basenameOf (const char *path) noexcept;
      static bool sameDir (const char *a, const char *b);
  };

  /* UTF-8 + ANSI SGR display width and clipping. */
  class DisplayWidth
  {
    public:
      static int clip (const char *text, int maxCols, int *outWidth = nullptr) noexcept;
      static int measure (const char *text) noexcept;
      static void putPadded (const char *text, int cols);
      static std::string joinPair (int innerCols, const char *lhs, const char *rhs);
  };

  /* Reverse mapping from Korean 2-beolsik IME code points back to QWERTY keys. */
  class HangulMapper
  {
    public:
      static std::string toKeys (unsigned int codePoint);
  };

  /* Semantic classification and naming of CUBRID FILE_TYPE / PAGE_TYPE values. */
  class FileTypeInfo
  {
    public:
      /* Kind index: 0=DATA, 1=INDEX, 2=CATALOG, 3=SYSTEM, 4=TEMP/ETC */
      static int kindIndex (FILE_TYPE t) noexcept;
      /* Object role: 0=heap, 1=index, 2=overflow appendage, -1=other */
      static int objectRole (FILE_TYPE t) noexcept;
      static const char *fileTypeName (FILE_TYPE t) noexcept;
      static std::string pageTypeTag (int ptype, signed char &colorOut);
      static bool isValidAnchor (int anchorType) noexcept;

      static const char *plainFamily (int kind) noexcept;
      static const char *brailleRamp (int level) noexcept;
      static int filePaletteColor (int index) noexcept;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_CORE_FORMAT_UTIL_HPP_
