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

#ifndef CUB_VOLMAP_RENDER_CELL_MODEL_HPP_
#define CUB_VOLMAP_RENDER_CELL_MODEL_HPP_

#include <cstddef>

#include "ondisk/CubridHeaders.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/Volume.hpp"

namespace cub_volmap
{
  constexpr size_t kCellStrMax = 40;

  constexpr int kPaintLeadReset = 0x1;
  constexpr int kPaintBgReset = 0x2;
  constexpr int kPaintDarkQmark = 0x4;

  /* Encapsulates interactive visual overlays on the map (replaces scattered globals). */
  struct HighlightState
  {
    int focusFile = -1;
    int markFile = -1;
    bool markClassOn = false;
    OID markClass{-1, -1, -1};
    ChainWalkResult chain;

    void clearMarks () noexcept
    {
      markFile = -1;
      markClassOn = false;
      OID_SET_NULL (&markClass);
    }
  };

  struct MapCell
  {
    long p0 = 0;
    long nresPages = 0;
    long nalloc = 0;
    long npagesCell = 0;
    int maj = -1;       // owner file index, -1 = none
    int kind = -1;      // FileTypeInfo::kindIndex, -1 = none
    int lvl = 0;        // 0..4 braille ramp step
    char state = ' ';   // 'F' '#' '~' '_' '?' '.' ' '
    signed char tone = 0;
    signed char resBg = -2; // -2 off, -1 cold, 0=237, 1=240
    signed char hwm = 0;
    signed char ovf = 0;
    signed char chj = 0;
    signed char bufBg = 0;  // 0 none, 1 clean, 2 unflushed
    long nbufCell = 0;
    long ndirtyCell = 0;
  };

  struct FgColor
  {
    int code = 37;
    bool is256 = false;

    bool operator== (const FgColor &o) const noexcept { return code == o.code && is256 == o.is256; }
    bool operator!= (const FgColor &o) const noexcept { return !(*this == o); }
    void formatSgr (char *buf, size_t sz) const noexcept;
  };

  /* Unified cell classification and painting shared by batch and interactive renderers. */
  class CellRenderer
  {
    public:
      static FgColor fileFgColor (const FileRegistry &files, int ownerIdx, int tone) noexcept;

      static MapCell classify (const Volume &vol, const FileRegistry &files, bool residencyOn,
			       const BufferPoolSnapshot &bufmap, bool scanActive, const HighlightState &hl,
			       long p0, long perPages, long totalPages, int &prevMaj, int &tone, bool toneBefore);

      static void paint (const MapCell &cell, const FileRegistry &files, const HighlightState &hl,
			 bool plain, int style, char *buf, size_t bufsz);

      static int mapToneAt (const Volume &vol, const FileRegistry &files, bool residencyOn,
			    const BufferPoolSnapshot &bufmap, bool scanActive, const HighlightState &hl,
			    int cellIdx, long perPages, long totalPages, int *majOut = nullptr);
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_RENDER_CELL_MODEL_HPP_
