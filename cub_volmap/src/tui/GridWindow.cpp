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

#include "tui/GridWindow.hpp"

namespace cub_volmap
{
  void GridWindow::clamp (int total, int sel) noexcept
  {
    if (w <= 0 || rows <= 0)
      {
	return;
      }
    const int vis = w * rows;
    if (vis >= total)
      {
	base = 0;
	more = false;
	return;
      }
    if (sel >= 0)
      {
	if (sel < base)
	  {
	    base = (sel / w) * w;
	  }
	else if (sel >= base + vis)
	  {
	    base = ((sel - vis) / w + 1) * w;
	  }
      }
    if (base > total - vis)
      {
	base = total - vis;
      }
    if (base < 0)
      {
	base = 0;
      }
    more = (base + vis < total);
  }

  int OverlayLayout::pickWidth (int scrCols, int frameW) noexcept
  {
    static constexpr int kCand[] = {kOvWideW, kOvPageW};
    const int room = (frameW > 0) ? frameW : scrCols;
    for (int c : kCand)
      {
	if (room - 4 >= (c + 4) + 6 && (c + 4) * 3 <= room)
	  {
	    return c;
	  }
      }
    return kOvPageW;
  }

  int OverlayLayout::gridWidth (int boxW) noexcept
  {
    int sets = boxW / kOvSetCells;
    if (sets < 1)
      {
	sets = 1;
      }
    return sets * kOvSetCells;
  }

  OverlayLayout OverlayLayout::calculate (int boxW, int availRows, int cellSects) noexcept
  {
    OverlayLayout lo;
    lo.boxW = boxW;
    const int gw = gridWidth (boxW);

    for (int sr = kOvSectMaxRows; sr >= kOvSectMinRows; sr--)
      {
	int pr = (sr * 3 + 1) / 2;
	const int pcap = (kPageGridCells + gw - 1) / gw;
	if (pr > pcap)
	  {
	    pr = pcap;
	  }
	const int need = (sr + 2) + (pr + 2 + 2) + kOvMinSlots + kOvMinInfo;
	if (need > availRows && sr > 2)
	  {
	    continue;
	  }
	if (need > availRows && sr == kOvSectMinRows)
	  {
	    const int slack = need - availRows;
	    pr = (pr - slack < 1) ? 1 : (pr - slack);
	  }
	lo.sectRows = sr;
	lo.pageRows = pr + 2;
	break;
      }

    const int sects = (cellSects > 0) ? cellSects : 1;
    int w = (boxW >= kSectNPages) ? kSectNPages : kOvSectRowW;
    int rows = (boxW >= kSectNPages) ? sects : (sects * 2);
    if (rows > kOvSectMaxRows)
      {
	rows = kOvSectMaxRows;
      }
    if (rows > lo.sectRows)
      {
	rows = lo.sectRows;
      }
    if (rows < 1)
      {
	rows = 1;
      }
    lo.sectW = w;
    lo.sectRows = rows;

    const int full = (kPageGridCells + gw - 1) / gw + 2;
    const int used = (lo.sectRows + 2) + (lo.pageRows + 2) + kOvMinSlots + kOvMinInfo;
    const int spare = availRows - used;
    if (lo.pageRows > full)
      {
	lo.pageRows = full;
      }
    else if (lo.pageRows < full && spare > 0)
      {
	const int grow = full - lo.pageRows;
	lo.pageRows += (grow < spare) ? grow : spare;
      }
    if (lo.pageRows < 3)
      {
	lo.pageRows = 3;
      }
    return lo;
  }

  int OverlayLayout::placeX (int scrCols, int mapRight, int w, bool leftSide, int mapRows, int scrRows) noexcept
  {
    constexpr int kOvInset = 3;
    const int mapLo = 2;
    const int mapHi = (mapRight > 0) ? (mapRight - 2) : (scrCols - 2);

    if (mapRight > 0 && (mapRows * 2 <= scrRows || scrCols >= kOvRightMinCols) && scrCols - mapRight >= w + 2)
      {
	return mapRight + 2;
      }
    int x0 = leftSide ? (mapLo + kOvInset) : (mapHi - w - kOvInset + 1);
    if (x0 < mapLo + 1)
      {
	x0 = mapLo + 1;
      }
    if (x0 + w > scrCols)
      {
	x0 = scrCols - w;
      }
    if (x0 < 1)
      {
	x0 = 1;
      }
    return x0;
  }
} // namespace cub_volmap
