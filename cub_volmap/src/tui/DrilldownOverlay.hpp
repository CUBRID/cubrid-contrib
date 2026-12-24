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

#ifndef CUB_VOLMAP_TUI_DRILLDOWN_OVERLAY_HPP_
#define CUB_VOLMAP_TUI_DRILLDOWN_OVERLAY_HPP_

#include <string>
#include <vector>

#include "storage/BufferPoolSnapshot.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/Volume.hpp"
#include "tui/GridWindow.hpp"
#include "tui/PreviewPanel.hpp"

namespace cub_volmap
{
  /* Last-drawn overlay coordinates for mouse hit-testing. */
  struct OverlayGeometry
  {
    int x0 = 0;
    int y0 = 0;
    int y1 = 0;
    int b1y = 0;
    int b2y = 0;
    int b2n = 0;
    int b3y = 0;
    int b3n = 0;
    int slotBase = 0;
    int nsl = 0;
  };

  /* Four stacked drill-down boxes (sector -> page -> slots -> info). */
  class DrilldownOverlay
  {
    public:
      struct DrawParams
      {
	Volume &vol;
	PreviewPanel &sectPanel;
	PreviewPanel &pagePanel;
	const RecordInspector &inspector;
	const BufferPoolSnapshot &bufmap;
	bool residencyOn;
	bool deepOn;
	bool asciiFrame;
	long sect;
	long pg;
	int ovSlot;
	int ovFocus;
	int scrCols;
	int scrRows;
	long sectDel;
	long sectDead;
	const std::string &info;
	bool leftSide;
	int mapRight;
	long cellP0;
	long cellNPg;
	int mapRows;
	const GridWindow &sectGrid;
	GridWindow &pageGrid;
	bool loading = false;
	const char *preReadPage = nullptr;
	bool preReadValid = false;
      };

      void draw (const DrawParams &p);
      const OverlayGeometry &geometry () const noexcept { return geom_; }

    private:
      int drawSectorBox (const DrawParams &p, int x0, int y, int w, long sectLo, long sectHi);
      int drawPageBox (const DrawParams &p, int x0, int y, int w, const SlottedPageInfo &sd);
      int drawSlotsBox (const DrawParams &p, int x0, int y, int w, bool hasPage,
			const std::vector<char> &iop, const SlottedPageInfo &sd);
      int drawInfoBox (int x0, int y, int w, const std::string &info, int scrRows, bool asciiFrame);

      OverlayGeometry geom_;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_TUI_DRILLDOWN_OVERLAY_HPP_
