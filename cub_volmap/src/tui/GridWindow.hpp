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

#ifndef CUB_VOLMAP_TUI_GRID_WINDOW_HPP_
#define CUB_VOLMAP_TUI_GRID_WINDOW_HPP_

#include "ondisk/CubridHeaders.hpp"

namespace cub_volmap
{
  constexpr int kOvMinW = 32;
  constexpr int kOvPageW = 32;
  constexpr int kOvWideW = 64;
  constexpr int kFvMinW = 32;
  constexpr int kOvRightMinCols = 300;
  constexpr int kOvRightMinRoom = 25;
  constexpr int kOvSetCells = 16;
  constexpr int kOvSectMaxRows = 4;
  constexpr int kOvSectMinRows = 2;
  constexpr int kOvSectRowW = 32;
  constexpr int kMapCellStep = 16;
  constexpr int kPageCellBytes = 64;
  constexpr int kPageGridCells = 256;

  constexpr int kOvMinSect = 3;
  constexpr int kOvMinPage = 6;
  constexpr int kOvMinSlots = 5;
  constexpr int kOvMinInfo = 5;
  constexpr int kOvMinTotal = kOvMinSect + kOvMinPage + kOvMinSlots + kOvMinInfo;

  /* Scrollable grid window state shared by sector and page grids. */
  struct GridWindow
  {
    int w = kOvPageW;
    int rows = 1;
    int base = 0;
    bool more = false;

    void clamp (int total, int sel) noexcept;
  };

  /* Computed drill-down layout for one frame. */
  struct OverlayLayout
  {
    int sectRows = 2;
    int sectW = 32;
    int pageRows = 6;
    int boxW = kOvPageW;

    static int pickWidth (int scrCols, int frameW) noexcept;
    static int gridWidth (int boxW) noexcept;
    static OverlayLayout calculate (int boxW, int availRows, int cellSects) noexcept;
    static int placeX (int scrCols, int mapRight, int w, bool leftSide, int mapRows, int scrRows) noexcept;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_TUI_GRID_WINDOW_HPP_
