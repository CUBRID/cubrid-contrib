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

#ifndef CUB_VOLMAP_TUI_FILE_LIST_OVERLAY_HPP_
#define CUB_VOLMAP_TUI_FILE_LIST_OVERLAY_HPP_

#include <string>
#include <vector>

#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/Volume.hpp"

namespace cub_volmap
{
  struct FileListRow
  {
    int fileIdx = -1;
    long firstSect = 0;
    int sectCount = 0;
  };

  struct FileListGeometry
  {
    int x0 = 0;
    int w = 0;
    int listY0 = 0;
    int rows = 0;
    int top = 0;
  };

  /* [f] File view overlay: lists files in the current volume grouped by object
   * (heap -> indexes -> overflows), tracks selection sync, renders, and hit-tests. */
  class FileListOverlay
  {
    public:
      void rebuild (const Volume &vol, const FileRegistry &files);

      /* Map fileIdx -> row index in rows_ (or -1). */
      int rowForFile (int fileIdx) const noexcept;

      void draw (FileRegistry &files, RecordInspector &inspector, int sel, int scrCols, int scrRows,
		 int innerW, int mapRight, bool leftSide, int mapRows, bool asciiFrame);

      /* Returns picked row index or -1 if click was outside the list. */
      int hitTest (int mx, int my) const noexcept;

      bool empty () const noexcept { return rows_.empty (); }
      int count () const noexcept { return static_cast<int> (rows_.size ()); }
      const FileListRow &row (int i) const noexcept { return rows_[static_cast<size_t> (i)]; }
      const FileListGeometry &geometry () const noexcept { return geom_; }

    private:
      std::vector<FileListRow> rows_;
      std::vector<int> fileToRow_; // fileIdx -> 1-based row index (0 = absent)
      FileListGeometry geom_;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_TUI_FILE_LIST_OVERLAY_HPP_
