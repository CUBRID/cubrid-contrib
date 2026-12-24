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

#ifndef CUB_VOLMAP_TUI_PREVIEW_PANEL_HPP_
#define CUB_VOLMAP_TUI_PREVIEW_PANEL_HPP_

#include <string>
#include <vector>

#include "render/CellModel.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/Volume.hpp"

namespace cub_volmap
{
  struct PreviewPanelGen
  {
    unsigned refresh = 0;
    unsigned slice = 0;
    bool operator== (const PreviewPanelGen &o) const noexcept { return refresh == o.refresh && slice == o.slice; }
    bool operator!= (const PreviewPanelGen &o) const noexcept { return !(*this == o); }
  };

  /* Drill-down grid panel model & renderer (used for both Sector grid and Page byte-distribution box). */
  class PreviewPanel
  {
    public:
      using PanelGen = PreviewPanelGen;
      static constexpr char kColorDim = 40;
      static constexpr char kColorOosLight = 50;
      static constexpr char kColorOosDark = 51;

      enum class PageViewKind
      {
	Empty = 0,
	Slotted,
	Ovf,
	NonSlotted,
	Encrypted,
	HeaderMismatch,
	CorruptHeader,
	ReadFailed
      };

      void ensure (int rows, int w);
      void clear ();
      void invalidateCache () noexcept;

      int fillSectorSpan (Volume &vol, const FileRegistry &files, const RecordInspector &inspector,
			  bool residencyOn, bool deepOn, bool scanActive,
			  long basePg, long pselPg, int tone0, long &sdel, long &sdead,
			  int &pselCellOut, int &pselToneOut, PanelGen gen = {});

      void fillPageBytes (Volume &vol, const FileRegistry &files, const RecordInspector &inspector,
			  bool residencyOn, long pg, int hlSlot, int pageScrollBase, int pageTone,
			  PanelGen gen = {}, const char *preReadPage = nullptr);

      void printRow (int row, bool scrollMarkerAtEnd = false) const;

      /* Grid accessors. */
      int rows () const noexcept { return rows_; }
      int width () const noexcept { return w_; }
      bool allocated () const noexcept { return !color_.empty (); }

      char glyphAt (int cell) const noexcept { return glyph_[static_cast<size_t> (cell)]; }
      char colorAt (int cell) const noexcept { return color_[static_cast<size_t> (cell)]; }
      void setScrollMarker (int cell) noexcept
      {
	if (cell >= 0 && static_cast<size_t> (cell) < glyph_.size ())
	  {
	    glyph_[static_cast<size_t> (cell)] = '+';
	    color_[static_cast<size_t> (cell)] = 0;
	  }
      }

      long selLo = 0;
      long selHi = 0;
      long basePg = 0;
      int hlCell = -1;
      int bytesPerCell = 0;
      bool isOvfPage = false;
      bool isOosPage = false;
      int ovfChunkIndex = -1;
      PageViewKind pageKind = PageViewKind::Empty;
      int pagePtype = 0;
      int mismatchVolId = -1;
      long mismatchPageId = -1;
      FgColor recFg{};
      long footVal[2] = {0, 0};

    private:
      void fillOnePage (const Volume &vol, const FileRegistry &files, const RecordInspector &inspector,
			bool residencyOn, bool deepOn, bool scanActive,
			long sect, long pg, int cell, const char *page, bool readable,
			int tone, long &sectDel, long &sectDead);

      bool buildPageByteGrid (const Volume &vol, const FileRegistry &files, const RecordInspector &inspector,
			      bool residencyOn, const char *iopage, long pg, int hlSlot,
			      int row0, int grows, int pageScrollBase, int pageTone,
			      long &del, long &dead, int &perOut);

      int rows_ = 0;
      int w_ = 0;
      std::vector<char> color_;
      std::vector<char> glyph_;
      std::vector<char> aux_;
      std::vector<char> rbg_;

      long cachedKey_ = -1;
      INT16 cachedVolId_ = -1;
      uint64_t cachedVolInst_ = 0;
      int cachedHl_ = -1;
      int cachedLevel_ = -1;
      int cachedBase_ = -1;
      int cachedTone_ = -1;
      bool cachedResAvail_ = false;
      unsigned cachedResGen_ = 0;
      PanelGen pageCacheGen_{};

      long sectCacheSelLo_ = 0;
      long sectCacheSelHi_ = -1;
      bool sectCacheResOn_ = false;
      bool sectCacheResAvail_ = false;
      bool sectCacheDeep_ = false;
      bool sectCacheScanActive_ = false;
      PanelGen sectCacheGen_{};
      int sectCacheCount_ = 0;
      long sectCacheSdel_ = 0;
      long sectCacheSdead_ = 0;
      std::vector<int> sectCellTones_;

      std::string foot_[2];
      int nfoot_ = 0;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_TUI_PREVIEW_PANEL_HPP_
