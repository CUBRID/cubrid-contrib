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

#include "tui/InteractiveViewer.hpp"
#include "core/FormatUtil.hpp"
#include "tui/HelpPager.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

namespace cub_volmap
{
  namespace
  {
    struct DirDelta
    {
      int dx;
      int dy;
    };

    /* Maps CSI arrow key suffix ('A'..'D') to (dx, dy). */
    constexpr DirDelta kArrowDelta[4] = {
      { 0, -1 }, // 'A' up
      { 0, 1 },  // 'B' down
      { 1, 0 },  // 'C' right
      { -1, 0 }  // 'D' left
    };

    /* Backspace / Space drill-down focus transitions indexed by current ovFocus_ (0..3). */
    constexpr int kBackFocus[4] = { 0, 0, 1, 0 };
    constexpr int kNextFocus[4] = { 1, 2, 3, 0 };
  } // namespace

  InteractiveViewer::InteractiveViewer (Options &opts, VolumeRepository &vols, FileRegistry &files,
                                        FileDiscovery &discovery, BufferPoolSnapshot &bufmap, ProcessMonitor &proc,
                                        DiskIoMonitor &io, RecordInspector &inspector)
      : opts_ (opts), vols_ (vols), files_ (files), discovery_ (discovery), bufmap_ (bufmap), proc_ (proc), io_ (io),
	inspector_ (inspector), status2_ ("new here? h = guide(\xed\x99\x94\xeb\xa9\xb4 "
                                          "\xed\x95\xb4\xec\x84\x9d \xea\xb0\x80\xec\x9d\xb4\xeb\x93\x9c) "
                                          " |  l = \xed\x95\x9c\xea\xb8\x80  |  arrows move, space "
                                          "inspect, enter zoom")
  {
  }

  void
  InteractiveViewer::computeFrameGeometry (Volume &vol, WorkerPool &workers, int scrCols, int scrRows, bool &fullOut)
  {
    const long totalPages = vol.totalPages ();
    mapw_ = std::min (240, scrCols) - 4;
    mapw_ -= mapw_ % 8;
    if (mapw_ < 8)
      {
	mapw_ = 8;
      }
    maph_ = std::max (1, scrRows - 9);
    const int ncells = mapw_ * maph_;
    perPages_ = (totalPages + ncells - 1) / ncells;
    perPages_ = ((perPages_ + kMapCellStep - 1) / kMapCellStep) * kMapCellStep;
    if (perPages_ < 1)
      {
	perPages_ = 1;
      }

    curX_ = std::min (curX_, mapw_ - 1);
    curY_ = std::min (curY_, maph_ - 1);
    const long nvalid = (totalPages + perPages_ - 1) / perPages_;
    if (static_cast<long> (curY_) * mapw_ + curX_ >= nvalid && nvalid > 0)
      {
	curY_ = static_cast<int> ((nvalid - 1) / mapw_);
	curX_ = static_cast<int> ((nvalid - 1) % mapw_);
      }

    if (highlight_.chain.volid >= 0 && highlight_.chain.volid != vol.volId ())
      {
	highlight_.chain.clear ();
	forceFull_ = true;
      }
    if (!panelOn_ && !fileViewOn_ && (highlight_.markFile >= 0 || highlight_.markClassOn))
      {
	highlight_.clearMarks ();
	forceFull_ = true;
      }

    if (fileViewOn_)
      {
	syncFileView (vol);
      }
    else
      {
	highlight_.focusFile = -1;
      }

    prevCx_ = std::min (prevCx_, mapw_ - 1);
    prevCy_ = std::min (prevCy_, maph_ - 1);

    const int ovWNew = OverlayLayout::pickWidth (scrCols, mapw_ + 4);
    if (ovWNew != ovWCur_)
      {
	ovWCur_ = ovWNew;
	pageGrid_.base = 0;
	forceFull_ = true;
      }
    const bool ovOutside
	= (OverlayLayout::placeX (scrCols, mapw_ + 4, ovWCur_ + 4, false, maph_, scrRows) == mapw_ + 6);
    const int ovLeftNow = ovOutside ? 2 : ((curX_ >= mapw_ / 2) ? 1 : 0);

    fullOut = forceFull_ || vi_ != prevVi_ || scrCols != prevCols_ || scrRows != prevRows_
	|| (panelOn_ && ovLeftNow != ovLeftPrev_);
    ovLeftPrev_ = panelOn_ ? ovLeftNow : -1;

    if (vi_ != prevVi_)
      {
	residRequestedVi_ = -1;
	residRequestedNSect_ = 0;
      }
    const size_t wantResPages = static_cast<size_t> (vol.totalPages ());
    if (opts_.residency && !vol.residency ().untrusted
        && (!vol.residency ().available () || vol.residency ().pageCount != wantResPages))
      {
	if (workers.isStarted ())
	  {
	    if (residRequestedVi_ != vi_ || residRequestedNSect_ != vol.nSectTotal ())
	      {
		residRequestedVi_ = vi_;
		residRequestedNSect_ = vol.nSectTotal ();
		workers.requestResidency (vi_);
	      }
	  }
	else
	  {
	    (void)vol.readResidency ();
	    residRequestedVi_ = vi_;
	    residRequestedNSect_ = vol.nSectTotal ();
	  }
      }

    if (static_cast<int> (cellOwner_.size ()) != ncells)
      {
	cellOwner_.assign (static_cast<size_t> (ncells), -1);
	cellState_.assign (static_cast<size_t> (ncells), ' ');
	cellP0_.assign (static_cast<size_t> (ncells), 0);
	cellAlloc_.assign (static_cast<size_t> (ncells), 0);
	cellRender_.resize (static_cast<size_t> (ncells));
	fullOut = true;
      }

    /* File view width. */
    int cap = std::min ((scrCols * 45) / 100, scrCols - 24 - 8);
    cap &= ~7;
    cap = std::clamp (cap, kFvMinW, 72);
    if (scrCols < kOvRightMinCols || scrCols - (mapw_ + 4) < kOvRightMinRoom)
      {
	int half = ((mapw_ + 4) / 2 - 4) & ~7;
	half = std::max (half, kFvMinW);
	cap = std::min (cap, half);
      }
    if (cap != fvW_)
      {
	fvW_ = cap;
	forceFull_ = true;
      }

    /* Drill-down panel layout. */
    const OverlayLayout prevOv = ovLayout_;
    const int ovY0 = (scrRows >= 7 + kOvMinTotal + 4) ? 7 : 4;
    const int ovAvail = scrRows - 4 - ovY0;
    const long cp0 = static_cast<long> (curY_ * mapw_ + curX_) * perPages_;
    const long slo = (cp0 >= 0) ? (cp0 / kSectNPages) : 0;
    const long shi = (cp0 >= 0 && perPages_ > 0) ? ((cp0 + perPages_ - 1) / kSectNPages) : slo;
    ovLayout_ = OverlayLayout::calculate (ovWCur_, ovAvail, static_cast<int> (shi - slo + 1));
    if (panelOn_
        && (ovLayout_.sectRows != prevOv.sectRows || ovLayout_.pageRows != prevOv.pageRows
            || ovLayout_.boxW != prevOv.boxW))
      {
	forceFull_ = true;
      }
    sectPanel_.ensure (ovLayout_.sectRows, ovLayout_.sectW);
    pagePanel_.ensure (ovLayout_.pageRows, OverlayLayout::gridWidth (ovWCur_));

    if (forceFull_)
      {
	fullOut = true;
      }
    if (!panelOn_ || discovery_.isScanActive ())
      {
	sectPanel_.clear ();
      }
  }

  void
  InteractiveViewer::syncFileView (Volume &vol)
  {
    const int curFiles = files_.count ();
    const unsigned curRefreshGen = refreshGen_.load (std::memory_order_relaxed);
    const unsigned curSliceGen = discovery_.scanSliceGen ();
    const bool curScanActive = discovery_.isScanActive ();
    if (!fvCacheValid_ || fvCacheVol_ != &vol || fvCacheVolId_ != vol.volId ()
	|| fvCacheNSect_ != vol.nSectTotal () || fvCacheFileCount_ != curFiles || fvCacheRefreshGen_ != curRefreshGen
	|| fvCacheScanSliceGen_ != curSliceGen || fvCacheScanActive_ != curScanActive)
      {
	fileList_.rebuild (vol, files_);
	fvCacheValid_ = true;
	fvCacheVol_ = &vol;
	fvCacheVolId_ = vol.volId ();
	fvCacheNSect_ = vol.nSectTotal ();
	fvCacheFileCount_ = curFiles;
	fvCacheRefreshGen_ = curRefreshGen;
	fvCacheScanSliceGen_ = curSliceGen;
	fvCacheScanActive_ = curScanActive;
      }
    if (fvSyncPg_ >= 0)
      {
	const long sxp = fvSyncPg_ / kSectNPages;
	if (sxp < vol.nSectTotal ())
	  {
	    const int r = fileList_.rowForFile (vol.read ().owner[static_cast<size_t> (sxp)]);
	    if (r >= 0)
	      {
		fvSel_ = r;
	      }
	  }
	fvSyncPg_ = -1;
	fvLastCc_ = curY_ * mapw_ + curX_;
      }

    const int cc9 = curY_ * mapw_ + curX_;
    if (cc9 != fvLastCc_)
      {
	const long p09 = static_cast<long> (cc9) * perPages_;
	if (p09 < vol.totalPages ())
	  {
	    const long s90 = p09 / kSectNPages;
	    const long s91 = std::min (static_cast<long> (vol.nSectTotal () - 1), (p09 + perPages_ - 1) / kSectNPages);
	    for (long sx = s90; sx <= s91; sx++)
	      {
		const int r = fileList_.rowForFile (vol.read ().owner[static_cast<size_t> (sx)]);
		if (r >= 0)
		  {
		    fvSel_ = r;
		    break;
		  }
	      }
	  }
	fvLastCc_ = cc9;
      }

    if (fvSel_ >= fileList_.count ())
      {
	fvSel_ = fileList_.empty () ? 0 : (fileList_.count () - 1);
      }
    highlight_.focusFile = fileList_.empty () ? -1 : fileList_.row (fvSel_).fileIdx;
    if (highlight_.focusFile >= 0 && !OID_ISNULL (&files_[highlight_.focusFile].classOid))
      {
	highlight_.markClassOn = true;
	highlight_.markClass = files_[highlight_.focusFile].classOid;
      }
    else
      {
	highlight_.markClassOn = false;
      }
  }

  void
  InteractiveViewer::updateDrilldownPanels (Volume &vol, WorkerPool &workers, long &ovPgOut, long &ovSdelOut,
                                            long &ovSdeadOut)
  {
    ovPgOut = -1;
    ovSdelOut = 0;
    ovSdeadOut = 0;
    if (!panelOn_ || !sectPanel_.allocated ())
      {
	return;
      }

    const long totalPages = vol.totalPages ();
    const int cc = curY_ * mapw_ + curX_;
    const long p0 = static_cast<long> (cc) * perPages_;
    long sect = -1;

    if (p0 < totalPages)
      {
	DKNSECTS psect = static_cast<DKNSECTS> (p0 / kSectNPages);
	if (cc != l0PselCell_ || perPages_ != l0PselPer_)
	  {
	    const long qend = std::min (p0 + perPages_, totalPages);
	    long pick = -1;
	    for (long q = p0; q < qend; q++)
	      {
		if (vol.isPageAllocated (q))
		  {
		    pick = q;
		    break;
		  }
	      }
	    if (pick < 0)
	      {
		pick = p0;
	      }
	    psect = static_cast<DKNSECTS> (pick / kSectNPages);
	    l0Psel_ = static_cast<int> (pick % kSectNPages);
	    l0PselSect_ = psect;
	    l0PselCell_ = cc;
	    l0PselPer_ = perPages_;
	    l0AnchorPg_ = pick;
	    ovSectOff_ = 0;
	  }

	const long spanSects = (perPages_ + kSectNPages - 1) / kSectNPages;
	const long lastSect = (totalPages - 1) / kSectNPages;
	ovSectOff_ = std::clamp (ovSectOff_, 0L, spanSects - 1);
	sect = static_cast<long> ((cc == l0PselCell_) ? l0PselSect_ : psect) + ovSectOff_;
	if (sect > lastSect)
	  {
	    sect = lastSect;
	  }
	ovPgOut = sect * kSectNPages + l0Psel_;
	l0AnchorPg_ = ovPgOut;
      }

    /* Mark owning object/file on map behind overlay. */
    {
      int mk = -1;
      bool clsOn = false;
      OID cls{ -1, -1, -1 };
      if (ovFocus_ >= 1 && sect >= 0 && sect < vol.nSectTotal ())
	{
	  mk = vol.read ().owner[static_cast<size_t> (sect)];
	}
      if (mk >= 0 && mk < files_.count () && !OID_ISNULL (&files_[mk].classOid))
	{
	  clsOn = true;
	  cls = files_[mk].classOid;
	  mk = -1;
	}
      if (mk != highlight_.markFile || clsOn != highlight_.markClassOn
          || (clsOn && !OID_EQ (&cls, &highlight_.markClass)))
	{
	  highlight_.markFile = mk;
	  highlight_.markClassOn = clsOn;
	  highlight_.markClass = cls;
	  forceFull_ = true;
	}
    }

    const bool pageChanged = (ovPgOut != ovAnchorPg_);
    if (pageChanged)
      {
	ovSlot_ = 0;
	ovByte_ = 0;
	pageGrid_.base = 0;
	ovAnchorPg_ = ovPgOut;
      }
    if (drilldown_.geometry ().nsl > 0 && ovSlot_ >= drilldown_.geometry ().nsl)
      {
	ovSlot_ = drilldown_.geometry ().nsl - 1;
      }

    if (sect < 0)
      {
	sectPanel_.clear ();
	pagePanel_.clear ();
	return;
      }

    const long cellP0 = std::max (0L, static_cast<long> (curY_ * mapw_ + curX_) * perPages_);
    int tone0 = CellRenderer::mapToneAt (vol, files_, opts_.residency, bufmap_, discovery_.isScanActive (), highlight_,
                                         curY_ * mapw_ + curX_, perPages_, totalPages);

    {
      const unsigned curGen = refreshGen_.load (std::memory_order_relaxed);
      if (curGen != lastOvfRefreshGen_)
	{
	  inspector_.invalidateOvfCache ();
	  sectPanel_.invalidateCache ();
	  pagePanel_.invalidateCache ();
	  lastOvfRefreshGen_ = curGen;
	}
    }

    ovLoading_ = false;
    ovPageBufValid_ = false;
    if (workers.warmSector (vi_, sect))
      {
	sectGrid_.w = std::max (1, sectPanel_.width ());
	sectGrid_.rows = std::max (1, sectPanel_.rows ());
	const long vis = static_cast<long> (sectGrid_.w) * sectGrid_.rows;
	const long tot = std::max (perPages_, vis);
	sectGrid_.clamp (static_cast<int> (tot), (ovPgOut >= 0) ? static_cast<int> (ovPgOut - cellP0) : -1);

	const long base = cellP0 + sectGrid_.base;
	{
	  const long s0 = cellP0 / kSectNPages;
	  const long sb = base / kSectNPages;
	  if (sb > s0)
	    {
	      int prevOw = (s0 < vol.nSectTotal ()) ? vol.read ().owner[static_cast<size_t> (s0)] : -1;
	      for (long sc = s0 + 1; sc <= sb && sc < vol.nSectTotal (); sc++)
		{
		  const int ow = vol.read ().owner[static_cast<size_t> (sc)];
		  if (ow >= 0)
		    {
		      if (prevOw >= 0 && ow != prevOw)
			{
			  tone0 ^= 1;
			}
		      prevOw = ow;
		    }
		}
	    }
	}
	sectPanel_.selLo = cellP0;
	sectPanel_.selHi = cellP0 + perPages_ - 1;
	sectPanel_.basePg = base;
	int pselCell = -1;
	int pselTone = tone0;
	const PreviewPanel::PanelGen panelGen{
	  refreshGen_.load (std::memory_order_acquire), discovery_.scanSliceGen ()
	};
	(void)sectPanel_.fillSectorSpan (vol, files_, inspector_, opts_.residency, opts_.deep,
	                                 discovery_.isScanActive (), base, ovPgOut, tone0, ovSdelOut, ovSdeadOut,
	                                 pselCell, pselTone, panelGen);
	sectPanel_.hlCell = pselCell;

	if (ovPgOut >= 0 && vol.isPageAllocated (ovPgOut))
	  {
	    ovPageBuf_.resize (static_cast<size_t> (vol.ioPageSize ()));
	    ovPageBufValid_ = vol.readIoPage (static_cast<PAGEID> (ovPgOut), ovPageBuf_.data ());
	    pagePanel_.fillPageBytes (vol, files_, inspector_, opts_.residency, ovPgOut, -1, pageGrid_.base, pselTone,
	                              panelGen, ovPageBufValid_ ? ovPageBuf_.data () : nullptr);
	    if (pageChanged && pagePanel_.isOvfPage && pagePanel_.ovfChunkIndex >= 0)
	      {
		ovSlot_ = pagePanel_.ovfChunkIndex;
	      }
	  }
	else
	  {
	    pagePanel_.clear ();
	  }
      }
    else
      {
	ovLoading_ = true;
	pagePanel_.clear ();
      }

    if (ovFocus_ == 2)
      {
	const int bpc = (pagePanel_.bytesPerCell > 0) ? pagePanel_.bytesPerCell : kPageCellBytes;
	const int total2 = std::max (1, (vol.userSize () + bpc - 1) / bpc);
	ovByte_ = std::clamp (ovByte_, 0, total2 - 1);
	const int grows = (pagePanel_.rows () > 2) ? (pagePanel_.rows () - 2) : 1;
	const int vis = grows * pagePanel_.width ();
	const int localIdx = ovByte_ - pageGrid_.base;
	pagePanel_.hlCell = (localIdx >= 0 && localIdx < vis) ? localIdx : -1;
      }
  }

  void
  InteractiveViewer::drawFrameBorder (int mapw, bool bottom, const char *lins, const char *lcol, const char *rins) const
  {
    const char *B = "\033[38;5;240m";
    const int lw = (lins != nullptr && lins[0] != '\0') ? DisplayWidth::measure (lins) : 0;
    const int rw = (rins != nullptr && rins[0] != '\0') ? DisplayWidth::measure (rins) : 0;
    int dashes = mapw + 2 - (lw > 0 ? lw + 4 : 0) - (rw > 0 ? rw + 4 : 0);
    if (dashes < 1)
      {
	dashes = 1;
      }
    std::printf ("\033[2K%s%s", B,
                 bottom ? BoxChrome::glyph (asciiFrame_, "\xe2\x95\xb0", "+")
                        : BoxChrome::glyph (asciiFrame_, "\xe2\x95\xad", "+"));
    if (lw > 0)
      {
	std::printf ("%s%s %s %s%s", BoxChrome::glyph (asciiFrame_, "\xe2\x94\xa4", "["), lcol != nullptr ? lcol : "",
	             lins, B, BoxChrome::glyph (asciiFrame_, "\xe2\x94\x9c", "]"));
      }
    for (int bi = 0; bi < dashes; bi++)
      {
	std::fputs (BoxChrome::glyph (asciiFrame_, "\xe2\x94\x80", "-"), stdout);
      }
    if (rw > 0)
      {
	std::printf ("%s\033[38;5;250m %s %s%s", BoxChrome::glyph (asciiFrame_, "\xe2\x94\xa4", "["), rins, B,
	             BoxChrome::glyph (asciiFrame_, "\xe2\x94\x9c", "]"));
      }
    std::printf ("%s\033[0m",
                 bottom ? BoxChrome::glyph (asciiFrame_, "\xe2\x95\xaf", "+")
                        : BoxChrome::glyph (asciiFrame_, "\xe2\x95\xae", "+"));
    if (!bottom)
      {
	std::fputs ("\r\n", stdout);
      }
  }

  void
  InteractiveViewer::drawTopBar (Volume &vol, int scrCols, long res, int64_t alloc, long switches) const
  {
    const bool narrow = (scrCols < 100);
    const std::string hsz = FormatUtil::humanBytes (static_cast<int64_t> (vol.totalPages ()) * vol.ioPageSize ());
    const std::string csz = FormatUtil::humanBytes (static_cast<int64_t> (perPages_) * vol.ioPageSize ());

    if (langKo_)
      {
	std::printf ("\033[H\033[2K"
	             "\033[31m\xe2\xa0\xbf\033[0m "
	             "\xec\xb9\xb4\xed\x83\x88\xeb\xa1\x9c\xea\xb7\xb8("
	             "\xec\x8b\x9c\xec\x8a\xa4\xed\x85\x9c)  "
	             "\033[34m\xe2\xa0\xbf\033[36m\xe2\xa0\xbf\033[0m "
	             "\xeb\x8d\xb0\xec\x9d\xb4\xed\x84\xb0  "
	             "\033[32m\xe2\xa0\xbf\033[35m\xe2\xa0\xbf\033[0m "
	             "\xec\x9d\xb8\xeb\x8d\xb1\xec\x8a\xa4  "
	             "\033[38;5;215m\xe2\xa0\xbf\033[38;5;172m\xe2\xa0\xbf\033[0m oos/ovf  "
	             "\xe2\xa0\xbf\xe2\xa0\xbe\xe2\xa0\xb6\xe2\xa0\xb4\xe2\xa0\xa4="
	             "\xed\x95\xa0\xeb\x8b\xb9\xeb\xa5\xa0 100..20%% "
	             "\033[38;5;208m\xe2\xa0\x82\033[0m "
	             "\xec\x98\x88\xec\x95\xbd-\xeb\xb9\x88 "
	             "\033[38;5;242m\xe2\xa0\x82\033[0m "
	             "\xeb\xaf\xb8\xec\x98\x88\xec\x95\xbd "
	             "\033[38;5;238m#\033[0m \xeb\xa9\x94\xed\x83\x80%s\r\n",
	             narrow ? ""
	                    : " \033[2m(\xed\x86\xa4 \xeb\xb0\x98\xec\xa0\x84 = "
	                      "\xeb\x8b\xa4\xeb\xa5\xb8 \xed\x8c\x8c\xec\x9d\xbc)\033[0m");
      }
    else
      {
	std::printf ("\033[H\033[2K"
	             "\033[31m\xe2\xa0\xbf\033[0m catalog(sys)  "
	             "\033[34m\xe2\xa0\xbf\033[36m\xe2\xa0\xbf\033[0m data  "
	             "\033[32m\xe2\xa0\xbf\033[35m\xe2\xa0\xbf\033[0m index  "
	             "\033[38;5;215m\xe2\xa0\xbf\033[38;5;172m\xe2\xa0\xbf\033[0m oos/ovf  "
	             "%s"
	             "\033[38;5;208m\xe2\xa0\x82\033[0m rsv-emt "
	             "\033[38;5;242m\xe2\xa0\x82\033[0m unr-rsv "
	             "\033[38;5;238m#\033[0m meta%s\r\n",
	             narrow ? "\xe2\xa0\xbf\xe2\xa0\xb6\xe2\xa0\xa4=alloc "
	                    : "\xe2\xa0\xbf\xe2\xa0\xbe\xe2\xa0\xb6\xe2\xa0\xb4\xe2"
	                      "\xa0\xa4=alloc 100..20% ",
	             narrow ? "" : " \033[2m(tone change = other file)\033[0m");
      }

    std::string scanmsg;
    const bool held = hold_.load (std::memory_order_relaxed);
    std::string hr;
    const bool showPaused = held && proc_.holdReason (hr);
    if (lastDiagCount_ > 0)
      {
	char db[48];
	std::snprintf (db, sizeof (db), "  \033[1;31m%s %d [!]\033[0;1m",
	               asciiFrame_ ? "!" : "\xe2\x9a\xa0", lastDiagCount_);
	scanmsg += db;
      }
    if (discovery_.isScanActive () && discovery_.scanTotal () > 0)
      {
	char sb[64];
	std::snprintf (sb, sizeof (sb), "  \033[33mscanning %d%%\033[0;1m",
	               static_cast<int> (100 * discovery_.scanProbed () / discovery_.scanTotal ()));
	scanmsg += sb;
      }
    if (showPaused)
      {
	scanmsg += std::string ("  \033[33m") + (asciiFrame_ ? "[paused] " : "\xe2\x8f\xb8 ") + hr
	    + " - scan/refresh paused, r = continue\033[0;1m";
      }
    else
      {
	const char *sst = proc_.serverStateName ();
	if (std::strcmp (sst, "running") == 0)
	  {
	    scanmsg += "  \033[32mserver: running\033[0;1m";
	  }
	else if (std::strcmp (sst, "running_unverified") == 0)
	  {
	    scanmsg += "  \033[33mserver: running_unverified\033[0;1m";
	  }
	else if (std::strcmp (sst, "not_running") == 0)
	  {
	    scanmsg += "  \033[2mserver: not_running\033[0;1m";
	  }
	else if (std::strcmp (sst, "unknown") == 0)
	  {
	    scanmsg += "  \033[2mserver: unknown\033[0;1m";
	  }
	else
	  {
	    scanmsg += std::string ("  \033[33mserver: ") + sst + "\033[0;1m";
	  }
	if (!proc_.snapshot ().util.empty () && proc_.holdReason (hr))
	  {
	    scanmsg += "  \033[33m" + hr + "\033[0;1m";
	  }
	if (io_.isBusy ())
	  {
	    char ib[128];
	    if (io_.hasSample ())
	      {
		std::snprintf (ib, sizeof (ib), "  \033[33mdisk %s busy %.0f%%%s\033[0;1m",
			       io_.deviceName ().c_str (), io_.utilPct (),
			       discovery_.isScanActive () ? " - scanning slowly" : "");
	      }
	    else
	      {
		std::snprintf (ib, sizeof (ib), "  \033[33mserver %.1f MB/s busy%s\033[0;1m",
			       io_.serverMbPerSec (), discovery_.isScanActive () ? " - scanning slowly" : "");
	      }
	    scanmsg += ib;
	  }
      }

    const long nsec = std::max (1L, (perPages_ + kSectNPages - 1) / kSectNPages);
    char zsfx[96], prog[24] = "";
    std::snprintf (zsfx, sizeof (zsfx), "(cell: %ld pages = %s, %s%ld sect)", perPages_, csz.c_str (),
                   (perPages_ % kSectNPages) ? "~" : "", nsec);
    if (!narrow)
      {
	std::snprintf (prog, sizeof (prog), "[%3d/%d] ", vi_ + 1, vols_.count ());
      }
    if (vol.stabOutOfRange ())
      {
	std::printf (narrow ? "\033[2K\033[1m%svolid %d  %s  sect unknown/%d resv  %s%s\033[0m\r\n"
			    : "\033[2K\033[1m%svolid %d  %s  sectors unknown/%d reserved (stab untrusted)  %s%s\033[0m\r\n",
		     prog, static_cast<int> (vol.volId ()), hsz.c_str (), vol.nSectTotal (), zsfx, scanmsg.c_str ());
      }
    else
      {
	std::printf (narrow ? "\033[2K\033[1m%svolid %d  %s  sect %ld/%d resv "
			      "(x64=%lld pg)  %s%s\033[0m\r\n"
			    : "\033[2K\033[1m%svolid %d  %s  sectors %ld/%d reserved "
			      "(x64 = %lld pages)  %s%s\033[0m\r\n",
		     prog, static_cast<int> (vol.volId ()), hsz.c_str (), res, vol.nSectTotal (),
		     static_cast<long long> (res) * kSectNPages, zsfx, scanmsg.c_str ());
      }

    std::string resinfo;
    if (opts_.residency && vol.residency ().available ())
      {
	const long npv = vol.totalPages ();
	const int sub = vol.ioPageSize () / 4096;
	char rb[64];
	std::snprintf (rb, sizeof (rb), "  resident %.1f%%",
	               npv > 0
	                   ? 100.0 * static_cast<double> (vol.residency ().resTotal) / (static_cast<double> (npv) * sub)
	                   : 0.0);
	resinfo += rb;
      }
    else if (opts_.residency && vol.residency ().untrusted)
      {
	resinfo += "  resident unknown (needs file owner or write permission)";
      }
    if (bufmap_.isEnabled () && bufmap_.isLoaded () && vol.bufmap ().available ())
      {
	const auto &bm = vol.bufmap ();
	char bb[128], fl[40] = "", fr[40] = "";
	if (bm.flushing > 0)
	  {
	    std::snprintf (fl, sizeof (fl), ", flushing %ld", bm.flushing);
	  }
	if (!discovery_.isScanActive () && bm.freed > 0)
	  {
	    std::snprintf (fr, sizeof (fr), ", freed %ld", bm.freed);
	  }
	std::snprintf (bb, sizeof (bb), "  buf %ld pages (unflushed %ld%s%s)", bm.total, bm.dirty, fl, fr);
	resinfo += bb;
      }

    const int64_t idlep = static_cast<int64_t> (res) * kSectNPages - alloc;
    const std::string isz = FormatUtil::humanBytes ((idlep > 0 ? idlep : 0) * vol.ioPageSize ());
    char stats[256];
    if (vol.stabOutOfRange ())
      {
	std::snprintf (stats, sizeof (stats),
	               narrow ? "pg unknown resv / %lld alloc  (idle unknown)  o-switch %ld%s"
	                      : "pages unknown reserved / %lld allocated  (idle unknown)  "
	                        "owner switches %ld%s",
	               static_cast<long long> (alloc), switches, resinfo.c_str ());
      }
    else if (discovery_.isScanActive ())
      {
	std::snprintf (stats, sizeof (stats),
	               narrow ? "pg %lld resv / %lld alloc  (idle ?)  o-switch %ld%s"
	                      : "pages %lld reserved / %lld allocated  (idle ?)  "
	                        "owner switches %ld%s",
	               static_cast<long long> (res) * kSectNPages, static_cast<long long> (alloc), switches,
	               resinfo.c_str ());
      }
    else
      {
	std::snprintf (stats, sizeof (stats),
	               narrow ? "pg %lld resv / %lld alloc  (idle %lld pg = %s)  o-switch %ld%s"
	                      : "pages %lld reserved / %lld allocated  (idle %lld pages = %s)  "
	                        "owner switches %ld%s",
	               static_cast<long long> (res) * kSectNPages, static_cast<long long> (alloc),
	               static_cast<long long> (idlep > 0 ? idlep : 0), isz.c_str (), switches, resinfo.c_str ());
      }

    if (vols_.hasUnsupportedSelected (opts_.volFilter))
      {
	const std::string ub = vols_.unsupportedBannerSelected (opts_.volFilter);
	const int cut = DisplayWidth::clip (ub.c_str (), std::max (1, scrCols - 4));
	std::printf ("\033[2K\033[33m! %.*s\033[0m\r\n", cut, ub.c_str ());
      }
    else
      {
	std::fputs ("\033[2K\r\n", stdout);
      }
    const char *dbn = opts_.dbName.empty () ? "?" : opts_.dbName.c_str ();
    const int room = mapw_ - 10 - DisplayWidth::measure (dbn);
    if (room > 0 && DisplayWidth::measure (stats) > room)
      {
	int cut = DisplayWidth::clip (stats, room);
	stats[cut] = '\0';
	while (cut > 0 && stats[cut - 1] == ' ')
	  {
	    stats[--cut] = '\0';
	  }
      }
    drawFrameBorder (mapw_, false, dbn, "\033[1;36m", stats);
  }

  void
  InteractiveViewer::drawMapGrid (Volume &vol)
  {
    const long totalPages = vol.totalPages ();
    const int ncells = mapw_ * maph_;
    int prevMaj = -1, tone = 0;
    vol.updateHwm ();

    for (int c = 0; c < ncells; c++)
      {
	if (c % mapw_ == 0)
	  {
	    std::printf (
		"\033[0m%s\033[2K\033[38;5;240m%s\033[0m ",
		(c > 0) ? (asciiFrame_ ? " \033[38;5;240m|\033[0m\r\n" : " \033[38;5;240m\xe2\x94\x82\033[0m\r\n") : "",
		BoxChrome::glyph (asciiFrame_, "\xe2\x94\x82", "|"));
	    cellPrinter_.reset ();
	    if (c > 0)
	      {
		TerminalGuard::rowSync (c / mapw_ - 1);
	      }
	  }

	const MapCell cell
	    = CellRenderer::classify (vol, files_, opts_.residency, bufmap_, discovery_.isScanActive (), highlight_,
	                              static_cast<long> (c) * perPages_, perPages_, totalPages, prevMaj, tone, true);
	const size_t idx = static_cast<size_t> (c);
	cellOwner_[idx] = cell.maj;
	cellState_[idx] = cell.state;
	cellP0_[idx] = cell.p0;
	cellAlloc_[idx] = cell.nalloc;

	char *cr = cellRender_[idx].data ();
	CellRenderer::paint (cell, files_, highlight_, false, kPaintLeadReset, cr, kCellStrMax);
	cellPrinter_.putCell (cr, c == curY_ * mapw_ + curX_, cursorBorder_);
      }
  }

  void
  InteractiveViewer::redrawMapRow (int r)
  {
    if (r < 0 || r >= maph_)
      {
	return;
      }
    std::printf ("\033[0m\033[%d;1H\033[2K\033[38;5;240m%s\033[0m ", 5 + r,
                 BoxChrome::glyph (asciiFrame_, "\xe2\x94\x82", "|"));
    cellPrinter_.reset ();
    const int rowBase = r * mapw_;
    for (int c = 0; c < mapw_; c++)
      {
	cellPrinter_.putCell (cellRender_[static_cast<size_t> (rowBase + c)].data (), r == curY_ && c == curX_,
	                      cursorBorder_);
      }
    std::printf ("\033[0m \033[38;5;240m%s\033[0m", BoxChrome::glyph (asciiFrame_, "\xe2\x94\x82", "|"));
  }

  void
  InteractiveViewer::restoreExposedOverlayRows (const Volume &vol, const OverlayGeometry &prevGeom, int prevW,
                                                const OverlayGeometry &newGeom)
  {
    if (prevW <= 0 || prevGeom.x0 <= 0)
      {
	return;
      }
    for (int y = prevGeom.y0; y <= prevGeom.y1; y++)
      {
	if (y >= newGeom.y0 && y <= newGeom.y1)
	  {
	    continue;
	  }
	if (prevGeom.x0 >= mapw_ + 5)
	  {
	    BoxChrome::clearRect (prevGeom.x0, y, prevW, 1);
	  }
	else if (y >= 5 && y < 5 + maph_)
	  {
	    redrawMapRow (y - 5);
	  }
	else if (y == 5 + maph_)
	  {
	    std::printf ("\033[%d;1H", y);
	    drawBottomFrameLine (vol);
	  }
      }
  }

  void
  InteractiveViewer::drawBottomFrameLine (const Volume &vol) const
  {
    const char *vclass = vol.isPurposeUnknown () ? "unknown"
			 : vol.isRuntimeTempFile () ? "temp temp"
			 : vol.isTempPurpose () ? "perm temp"
			 : "perm";
    char vt[256];
    std::snprintf (vt, sizeof (vt), "%s vol %d: %s", vclass, static_cast<int> (vol.volId ()), vol.path ().c_str ());

    char ts[32] = "";
    const time_t nowt = std::time (nullptr);
    struct tm tmv;
    if (localtime_r (&nowt, &tmv) != nullptr)
      {
	std::strftime (ts, sizeof (ts), "%m-%d %H:%M:%S", &tmv);
      }

    const int keep = mapw_ - 6 - (ts[0] != '\0' ? static_cast<int> (std::strlen (ts)) + 4 : 0);
    const int tl = static_cast<int> (std::strlen (vt));
    if (keep <= 4)
      {
	vt[0] = '\0';
      }
    else if (tl > keep)
      {
	size_t off = static_cast<size_t> (tl - keep);
	/* Step past any UTF-8 continuation bytes after '..' so left-truncation never splits a codepoint. */
	size_t tailOff = off + 2;
	while (tailOff < static_cast<size_t> (tl) && (static_cast<unsigned char> (vt[tailOff]) & 0xC0) == 0x80)
	  {
	    tailOff++;
	  }
	const size_t tailLen = static_cast<size_t> (tl) - tailOff;
	vt[0] = '.';
	vt[1] = '.';
	std::memmove (vt + 2, vt + tailOff, tailLen + 1);
      }
    drawFrameBorder (mapw_, true, ts, "\033[38;5;245m", vt);
  }

  void
  InteractiveViewer::drawBottomBorder (const Volume &vol) const
  {
    std::printf ("\033[0m \033[38;5;240m%s\r\n", BoxChrome::glyph (asciiFrame_, "\xe2\x94\x82", "|"));
    drawBottomFrameLine (vol);
  }

  void
  InteractiveViewer::drawStatusBar (const std::string &statusText, int scrCols, int scrRows) const
  {
    std::string buf = statusText;
    const int maxw = scrCols - 2;
    std::printf ("\033[0m\033[%d;1H\033[2K", scrRows - 3);

    int li = 0;
    const size_t hintPos = buf.find ('\x01');
    if (hintPos != std::string::npos)
      {
	const std::string prefix = buf.substr (0, hintPos);
	if (DisplayWidth::measure (prefix.c_str ()) <= maxw)
	  {
	    buf[hintPos] = ' ';
	    li = static_cast<int> (hintPos) + 1;
	  }
      }
    if (li == 0)
      {
	li = DisplayWidth::clip (buf.c_str (), maxw);
      }
    for (char &ch : buf)
      {
	if (ch == '\x01')
	  {
	    ch = ' ';
	  }
      }
    std::printf ("\033[%d;1H\033[2K %.*s\033[0m\r\n", scrRows - 2, li, buf.c_str ());

    const char *p2 = buf.c_str () + li;
    const int li2 = DisplayWidth::clip (p2, maxw);
    std::printf ("\033[2K %.*s\033[0m\r\n", li2, p2);

    char l3[256];
    if (langKo_)
      {
	std::snprintf (l3, sizeof (l3),
	               scrCols < 100 ? " [sp/rtn/tab]%s [1-3]%s [f]%s [r]%s [a]%s%s [m]%s%s [!]\xec\xa7\x84\xeb\x8b\xa8 [l]English "
	                               "[h]%s [q]%s"
	                             : " [sp/rtn/tab]%s [1-3]%s [f]%s [bksp]\xec\x9c\x84\xeb\xa1\x9c "
	                               "[<>]\xeb\xb3\xbc\xeb\xa5\xa8\xed\x8c\x8c\xec\x9d\xbc [r]%s "
	                               "[a]%s%s [m]%s%s [!]\xec\xa7\x84\xeb\x8b\xa8 [l]English [h]%s [q]%s",
	               "\xeb\x93\x9c\xeb\xa6\xb4\xeb\x8b\xa4\xec\x9a\xb4", "\xeb\xb0\x95\xec\x8a\xa4",
	               "\xed\x8c\x8c\xec\x9d\xbc", "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8",
	               "\xec\x9e\x90\xeb\x8f\x99", autoRefresh_ ? ":ON" : "", "\xec\x83\x81\xec\xa3\xbc",
	               opts_.residency ? ":ON" : "", "\xeb\x8f\x84\xec\x9b\x80\xeb\xa7\x90",
	               "\xec\xa2\x85\xeb\xa3\x8c");
      }
    else
      {
	std::snprintf (l3, sizeof (l3),
	               scrCols < 100 ? " [sp/rtn/tab]drill-down [1-3]box [f]iles [r]efresh [a]uto%s "
	                               "[m]resid%s [!]diag [l]\xed\x95\x9c\xea\xb8\x80 [h]elp [q]uit"
	                             : " [sp/rtn/tab]drill-down [1-3]box [f]iles [bksp]up [<>]volfile "
	                               "[r]efresh [a]uto%s [m]resid%s [!]diag [l]\xed\x95\x9c\xea\xb8\x80 "
	                               "[h]elp [q]uit",
	               autoRefresh_ ? ":ON" : "", opts_.residency ? ":ON" : "");
      }
    const int li3 = DisplayWidth::clip (l3, std::max (0, scrCols - 1));
    std::printf ("\033[2K\033[2m%.*s\033[0m", li3, l3);
  }

  void
  InteractiveViewer::buildOverlayInfo (Volume &vol, long ovPg, long ovSdel, long ovSdead)
  {
    std::string ovinfo;
    std::string ovshort;
    const int scanPct = (discovery_.scanTotal () > 0)
	? static_cast<int> (100 * discovery_.scanProbed () / discovery_.scanTotal ())
	: 0;

    if (ovLoading_)
      {
	ovHeap_ = loc ("loading...", "\xec\x9d\xbd\xeb\x8a\x94 \xec\xa4\x91...");
	ovLive_ = ovHeap_;
	return;
      }

    const char *prePage = ovPageBufValid_ ? ovPageBuf_.data () : nullptr;
    if (ovPg >= 0 && ovFocus_ > 0)
      {
	if (ovFocus_ == 3)
	  {
	    ovinfo = inspector_.describeSlot (vol, ovPg, ovSlot_, prePage);
	    ovshort = inspector_.describeSlotShort (vol, ovPg, ovSlot_, prePage);
	  }
	  else if (ovFocus_ == 2)
	  {
	    if (pagePanel_.pageKind == PreviewPanel::PageViewKind::Encrypted
	        || pagePanel_.pageKind == PreviewPanel::PageViewKind::ReadFailed
	        || pagePanel_.pageKind == PreviewPanel::PageViewKind::HeaderMismatch
	        || pagePanel_.pageKind == PreviewPanel::PageViewKind::CorruptHeader
	        || pagePanel_.pageKind == PreviewPanel::PageViewKind::NonSlotted)
	      {
		char b1[256], b2[256];
		if (pagePanel_.pageKind == PreviewPanel::PageViewKind::Encrypted)
		  {
		    std::snprintf (b1, sizeof (b1),
		                   loc ("page %ld: TDE encrypted page (cannot inspect plaintext slots)",
		                        "\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 %ld: TDE \xec\x95\x94\xed\x98\xb8\xed\x99\x94 \xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 (\xed\x8f\x89\xeb\xac\xb8 \xec\x8a\xac\xeb\xa1\xaf \xec\xa1\xb0\xed\x9a\x8c \xeb\xb6\x88\xea\xb0\x80)"),
		                   ovPg);
		    std::snprintf (b2, sizeof (b2), "%s", loc ("TDE encrypted page", "TDE \xec\x95\x94\xed\x98\xb8\xed\x99\x94"));
		  }
		else if (pagePanel_.pageKind == PreviewPanel::PageViewKind::ReadFailed)
		  {
		    std::snprintf (b1, sizeof (b1),
		                   loc ("page %ld: I/O read failed (could not read page bytes)",
		                        "\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 %ld: I/O \xec\x9d\xbd\xea\xb8\xb0 \xec\x8b\xa4\xed\x8c\xa8"),
		                   ovPg);
		    std::snprintf (b2, sizeof (b2), "%s", loc ("I/O read failed", "I/O \xec\x9d\xbd\xea\xb8\xb0 \xec\x8b\xa4\xed\x8c\xa8"));
		  }
		else if (pagePanel_.pageKind == PreviewPanel::PageViewKind::HeaderMismatch)
		  {
		    std::snprintf (b1, sizeof (b1),
		                   loc ("page %ld: page header ID mismatch (says vol %d page %ld)",
		                        "\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 %ld: \xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 \xed\x97\xa4\xeb\x8d\x94 ID \xeb\xb6\x88\xec\x9d\xbc\xec\xb9\x98 (vol %d page %ld)"),
		                   ovPg, pagePanel_.mismatchVolId, pagePanel_.mismatchPageId);
		    std::snprintf (b2, sizeof (b2), "%s", loc ("header ID mismatch", "\xed\x97\xa4\xeb\x8d\x94 ID \xeb\xb6\x88\xec\x9d\xbc\xec\xb9\x98"));
		  }
		else if (pagePanel_.pageKind == PreviewPanel::PageViewKind::CorruptHeader)
		  {
		    std::snprintf (b1, sizeof (b1),
		                   loc ("page %ld: corrupt slotted page header (invalid nslots/offset)",
		                        "\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 %ld: \xec\x86\x90\xec\x83\x81\xeb\x90\x9c \xec\x8a\xac\xeb\xa1\xaf \xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 \xed\x97\xa4\xeb\x8d\x94"),
		                   ovPg);
		    std::snprintf (b2, sizeof (b2), "%s", loc ("corrupt slotted header", "\xec\x86\x90\xec\x83\x81\xeb\x90\x9c \xed\x97\xa4\xeb\x8d\x94"));
		  }
		else
		  {
		    signed char pc = 0;
		    const std::string pt = FileTypeInfo::pageTypeTag (pagePanel_.pagePtype, pc);
		    std::snprintf (b1, sizeof (b1),
		                   loc ("page %ld: %s (non-slotted internal page, no slot directory)",
		                        "\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 %ld: %s (\xeb\xb9\x84\xec\x8a\xac\xeb\xa1\xaf \xeb\x82\xb4\xeb\xb6\x80 \xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80, \xec\x8a\xac\xeb\xa1\xaf \xec\x97\x86\xec\x9d\x8c)"),
		                   ovPg, pt.c_str ());
		    std::snprintf (b2, sizeof (b2), "%s (non-slotted)", pt.c_str ());
		  }
		ovinfo = b1;
		ovshort = b2;
	      }
	    else if (pagePanel_.bytesPerCell <= 0)
	      {
		char b1[128];
		std::snprintf (b1, sizeof (b1),
		               loc ("page %ld: loading...", "\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 %ld: \xec\x9d\xbd\xeb\x8a\x94 \xec\xa4\x91..."),
		               ovPg);
		ovinfo = b1;
		ovshort = loc ("loading...", "\xec\x9d\xbd\xeb\x8a\x94 \xec\xa4\x91...");
	      }
	    else
	      {
		static const char *const kBcls[6]
		    = { "record", "contiguous free", "slot directory", "fragmented free", "selected slot",
		        "page header" };
		static const char *const kOvfBcls[6]
		    = { "ovf payload", "unused free", "slot directory", "fragmented free", "selected slot",
		        "ovf header" };
		const long o0 = static_cast<long> (ovByte_) * pagePanel_.bytesPerCell;
		const int grows2 = (pagePanel_.rows () > 2) ? (pagePanel_.rows () - 2) : 1;
		const int vis2 = grows2 * pagePanel_.width ();
		const int localIdx = ovByte_ - pageGrid_.base;
		const int cl2 = (pagePanel_.allocated () && localIdx >= 0 && localIdx < vis2
		                 && pagePanel_.glyphAt (localIdx) == 'b' && pagePanel_.colorAt (localIdx) >= 10
		                 && pagePanel_.colorAt (localIdx) <= 15)
		    ? (pagePanel_.colorAt (localIdx) - 10)
		    : -1;
		const char *cn2 = (cl2 < 0)              ? loc ("(empty cell)", "(\xeb\xb9\x88 \xec\xb9\xb8)")
		    : pagePanel_.isOvfPage               ? kOvfBcls[cl2]
		    : (pagePanel_.isOosPage && cl2 == 0) ? "oos chunk"
		                                         : kBcls[cl2];
		char b1[256], b2[256];
		std::snprintf (b1, sizeof (b1),
		               loc ("page %ld  ~bytes %ld..%ld: %s  (cell = %dB)",
		                    "\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 %ld  "
		                    "~\xeb\xb0\x94\xec\x9d\xb4\xed\x8a\xb8 %ld..%ld: %s  "
		                    "(\xec\x85\x80 = %dB)"),
		               ovPg, o0, o0 + pagePanel_.bytesPerCell - 1, cn2, pagePanel_.bytesPerCell);
		std::snprintf (b2, sizeof (b2),
		               loc ("%s  (~bytes %ld..%ld)", "%s  (~\xeb\xb0\x94\xec\x9d\xb4\xed\x8a\xb8 %ld..%ld)"), cn2,
		               o0, o0 + pagePanel_.bytesPerCell - 1);
		ovinfo = b1;
		ovshort = b2;
	      }
	  }
	else if (ovPg == 0)
	  {
	    ovinfo = inspector_.describeVolumeHeader (vol, prePage);
	    ovshort = ovinfo;
	  }
	else
	  {
	    const long sect1 = ovPg / kSectNPages;
	    const int ow1 = vol.read ().owner[static_cast<size_t> (sect1)];
	    const char st1 = (ow1 >= 0) ? 'F'
			     : (vol.stabOutOfRange () ? '?' : (vol.read ().stab[static_cast<size_t> (sect1)] ? '_' : '.'));
	    ovinfo = inspector_.describeCell (vol, 1, st1, ow1, ovPg, 1, bufmap_, langKo_, scanPct,
	                                      refreshGen_.load (std::memory_order_relaxed), asciiFrame_,
	                                      discovery_.trackerState (), discovery_.sweepLeft (), prePage);

	    int usern = 0, ftabn = 0, tden = 0;
	    const int panelCells = sectPanel_.width () * sectPanel_.rows ();
	    const int startC = static_cast<int> (sect1 * kSectNPages - sectPanel_.basePg);
	    for (int pgOff = 0; pgOff < kSectNPages; pgOff++)
	      {
		const int c9 = startC + pgOff;
		if (c9 < 0 || c9 >= panelCells)
		  {
		    continue;
		  }
		switch (sectPanel_.glyphAt (c9))
		  {
		  case 'b':
		    usern++;
		    break;
		  case '#':
		    ftabn++;
		    break;
		  case 'E':
		    tden++;
		    break;
		  default:
		    break;
		  }
	      }
	    const std::string off9
		= FormatUtil::humanBytes (static_cast<int64_t> (sect1) * kSectNPages * vol.ioPageSize ());
	    std::string ln3;
	    if (opts_.residency && vol.residency ().available ())
	      {
		int resn = 0;
		const long pg9 = sect1 * kSectNPages;
		for (int c9 = 0; c9 < kSectNPages; c9++)
		  {
		    resn += (vol.residency ().pageRes (static_cast<size_t> (pg9 + c9)) > 0) ? 1 : 0;
		  }
		char rb[32];
		std::snprintf (rb, sizeof (rb), "\nres %d/64", resn);
		ln3 += rb;
	      }
	    if (opts_.deep && (ovSdel > 0 || ovSdead > 0))
	      {
		char db[64];
		std::snprintf (db, sizeof (db), "%sdel %ld vac %ld", ln3.empty () ? "\n" : "  ", ovSdel, ovSdead);
		ln3 += db;
	      }
	    char sb[256];
	    std::snprintf (sb, sizeof (sb),
	                   loc ("sect %ld @ %s\nalloc %d/64 (data %d ftab %d%s)%s",
	                        "\xec\x84\xb9\xed\x84\xb0 %ld @ %s\n\xed\x95\xa0\xeb\x8b\xb9 "
	                        "%d/64 (data %d ftab %d%s)%s"),
	                   sect1, off9.c_str (), usern + ftabn, usern, ftabn, (tden > 0) ? " E+" : "", ln3.c_str ());
	    ovshort = sb;
	  }
      }

    if (!ovinfo.empty ())
      {
	ovLive_ = ovinfo;
      }
    if (ovFocus_ >= 1 && ovPg >= 0)
      {
	const std::string fl
	    = inspector_.fileIdentityLine (vol, ovPg / kSectNPages, discovery_.trackerState (), asciiFrame_);
	if (!fl.empty ())
	  {
	    ovshort = fl + "\n" + ovshort;
	  }
      }
    ovHeap_ = (ovFocus_ >= 1) ? ovshort : "";
  }

  bool
  InteractiveViewer::reconcileVolumeIndex (INT16 prevVolId)
  {
    fvCacheValid_ = false;
    sectPanel_.invalidateCache ();
    pagePanel_.invalidateCache ();
    if (vols_.count () <= 0)
      {
	vi_ = 0;
	return false;
      }
    const int oldVi = vi_;
    int newVi = -1;
    if (prevVolId >= 0)
      {
	for (int i = 0; i < vols_.count (); i++)
	  {
	    if (vols_.at (i).volId () == prevVolId)
	      {
		newVi = i;
		break;
	      }
	  }
      }
    if (newVi >= 0)
      {
	vi_ = newVi;
	if (newVi != oldVi)
	  {
	    l0PselCell_ = -1;
    l0PselSect_ = 0;
    l0Psel_ = 0;
    l0AnchorPg_ = -1;
    ovSectOff_ = 0;
    ovAnchorPg_ = -1;
    ovSlot_ = 0;
    ovByte_ = 0;
    sectGrid_.base = 0;
    pageGrid_.base = 0;
    fvLastCc_ = -1;
    forceFull_ = true;
    prevVi_ = -1;
	    residRequestedVi_ = -1;
	  }
	return true;
      }
    int pick = -1;
    for (int i = 0; i < vols_.count (); i++)
      {
	if (opts_.volFilter.isSelected (vols_.at (i).volId ()))
	  {
	    pick = i;
	    break;
	  }
      }
    if (opts_.volFilter.isEnabled () && pick < 0)
      {
	return false;
      }
    vi_ = (pick >= 0) ? pick : std::max (0, std::min (oldVi, vols_.count () - 1));
    l0PselCell_ = -1;
    l0PselSect_ = 0;
    l0Psel_ = 0;
    l0AnchorPg_ = -1;
    ovSectOff_ = 0;
    ovAnchorPg_ = -1;
    ovSlot_ = 0;
    ovByte_ = 0;
    sectGrid_.base = 0;
    pageGrid_.base = 0;
    fvLastCc_ = -1;
    forceFull_ = true;
    prevVi_ = -1;
    residRequestedVi_ = -1;
    curX_ = 0;
    curY_ = 0;
    panelOn_ = false;
    ovFocus_ = 0;
    fileViewOn_ = false;
    highlight_.clearMarks ();
    highlight_.chain.clear ();
    highlight_.focusFile = -1;
    return true;
  }

  bool
  InteractiveViewer::tryPendingTempRescan (WorkerPool &workers, bool &volsEmptyOut)
  {
    volsEmptyOut = false;
    if (!pendingTempRescan_)
      {
	return false;
      }
    const INT16 prevVolId = (vi_ >= 0 && vi_ < vols_.count ()) ? vols_.at (vi_).volId () : -1;
    bool ran = false;
    workers.endUiRead ();
    const bool listChanged = workers.runWithListBarrier (
	[this] ()
	  {
	    const bool changed = vols_.rescanLiveVolumes (opts_.volFilter, true, permInodeChanged_);
	    if (changed)
	      {
		discovery_.syncVolumeList ();
	      }
	    return changed;
	  },
	&ran);
    workers.beginUiRead ();
    if (!ran)
      {
	return false;
      }
    pendingTempRescan_ = false;
    if (!listChanged)
      {
	return false;
      }
    if (!reconcileVolumeIndex (prevVolId))
      {
	volsEmptyOut = true;
	return true;
      }
    if (bufmap_.isLoaded ())
      {
	(void) bufmap_.remapIfNeeded (vols_);
      }
    return true;
  }

  bool
  InteractiveViewer::handleRefreshKey (WorkerPool &workers)
  {
    if (hold_.load (std::memory_order_relaxed))
      {
	holdOverride_ = true;
	hold_.store (false, std::memory_order_relaxed);
	status2_ = loc ("continuing while it runs - reads compete with it",
	                "\xea\xb7\xb8 \xec\x9e\x91\xec\x97\x85 "
	                "\xec\xa4\x91\xec\x97\x90\xeb\x8f\x84 \xea\xb3\x84\xec\x86\x8d - "
	                "\xec\x9d\xbd\xea\xb8\xb0\xea\xb0\x80 "
	                "\xea\xb2\xbd\xed\x95\xa9\xed\x95\xa9\xeb\x8b\x88\xeb\x8b\xa4");
	workers.wakeWorkerA ();
	forceFull_ = true;
	return true;
      }
    if (bufmap_.isEnabled () && bufmap_.reloadIfChanged (vols_))
      {
	forceFull_ = true;
      }

    const INT16 prevVolId = (vi_ >= 0 && vi_ < vols_.count ()) ? vols_.at (vi_).volId () : -1;
    bool barrierRan = false;
    workers.endUiRead ();
    const bool listChanged = workers.runWithListBarrier (
	[this] ()
	  {
	    const bool changed = vols_.rescanLiveVolumes (opts_.volFilter, true, permInodeChanged_);
	    if (changed)
	      {
		discovery_.syncVolumeList ();
	      }
	    return changed;
	  },
	&barrierRan);
    workers.beginUiRead ();
    if (!barrierRan)
      {
	pendingTempRescan_ = true;
      }
    else
      {
	pendingTempRescan_ = false;
	if (listChanged)
	  {
	    if (!reconcileVolumeIndex (prevVolId))
	      {
		return false;
	      }
	    if (bufmap_.isLoaded ())
	      {
		(void) bufmap_.remapIfNeeded (vols_);
	      }
	    forceFull_ = true;
	  }
      }

    if (discovery_.isScanActive ())
      {
	char sb[128];
	std::snprintf (sb, sizeof (sb),
	               barrierRan
	                   ? loc ("initial scan in progress (%d%%)",
	                          "\xec\xb4\x88\xea\xb8\xb0 \xec\x8a\xa4\xec\xba\x94 "
	                          "\xec\xa7\x84\xed\x96\x89 \xec\xa4\x91 (%d%%)")
	                   : loc ("initial scan in progress (%d%%, temp volume rescan queued)",
	                          "\xec\xb4\x88\xea\xb8\xb0 \xec\x8a\xa4\xec\xba\x94 "
	                          "\xec\xa7\x84\xed\x96\x89 \xec\xa4\x91 (%d%%, "
	                          "\xec\x9e\x84\xec\x8b\x9c \xeb\xb3\xbc\xeb\xa5\xa8 "
	                          "\xec\x9e\xac\xec\x8a\xa4\xec\xba\x94 \xeb\x8c\x80\xea\xb8\xb0)"),
	               discovery_.scanTotal () > 0
	                   ? static_cast<int> (100 * discovery_.scanProbed () / discovery_.scanTotal ())
	                   : 0);
	status2_ = sb;
	return true;
      }

    if (workers.isStarted ())
      {
	workers.requestRefresh (opts_.residency ? vi_ : -1);
	forceFull_ = true;
	status2_ = barrierRan ? loc ("refreshing in background...",
	                             "\xeb\xb0\xb1\xea\xb7\xb8\xeb\x9d\xbc\xec\x9a\xb4\xeb\x93\x9c "
	                             "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 \xec\xa4\x91...")
			      : loc ("refreshing in background (temp volume rescan queued)...",
	                             "\xeb\xb0\xb1\xea\xb7\xb8\xeb\x9d\xbc\xec\x9a\xb4\xeb\x93\x9c "
	                             "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 \xec\xa4\x91 "
	                             "(\xec\x9e\x84\xec\x8b\x9c \xeb\xb3\xbc\xeb\xa5\xa8 "
	                             "\xec\x9e\xac\xec\x8a\xa4\xec\xba\x94 \xeb\x8c\x80\xea\xb8\xb0)...");
      }
    else
      {
	bool ok = false;
	bool ioErr = false;
	try
	  {
	    ok = discovery_.refresh (&ioErr);
	  }
	catch (const std::bad_alloc &)
	  {
	    ok = false;
	  }
	if (ok)
	  {
	    refreshGen_.fetch_add (1, std::memory_order_relaxed);
	    if (opts_.residency && vi_ >= 0 && vi_ < vols_.count ())
	      {
		(void)vols_.at (vi_).readResidency ();
		residRequestedVi_ = vi_;
		residRequestedNSect_ = vols_.at (vi_).nSectTotal ();
	      }
	    forceFull_ = true;
	    INT16 failVol = -1;
	    int failErrno = 0;
	    if (ioErr && discovery_.lastRefreshIoFail (failVol, failErrno))
	      {
		char eb[192];
		std::snprintf (eb, sizeof (eb), "refreshed with vol %d I/O error (%s)", static_cast<int> (failVol),
		               std::strerror (failErrno));
		status2_ = eb;
	      }
	    else if (permInodeChanged_)
	      {
		status2_ = loc ("permanent volume file replaced on disk (restart viewer)",
		                "\xec\x98\x81\xea\xb5\xac \xeb\xb3\xbc\xeb\xa5\xa8 inode \xeb\xb3\x80\xea\xb2\xbd\xeb\x90\xa8 (\xeb\xb7\xb0\xec\x96\xb4 \xec\x9e\xac\xec\x8b\x9c\xec\x9e\x91 \xed\x95\x84\xec\x9a\x94)");
	      }
	    else
	      {
		status2_ = loc ("refreshed (incremental)",
		                "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 "
		                "\xec\x99\x84\xeb\xa3\x8c (\xec\xa6\x9d\xeb\xb6\x84)");
	      }
	  }
	else if (ioErr)
	  {
	    forceFull_ = true;
	    INT16 failVol = -1;
	    int failErrno = 0;
	    if (discovery_.lastRefreshIoFail (failVol, failErrno))
	      {
		char eb[192];
		std::snprintf (eb, sizeof (eb), "refresh skipped: vol %d stab read failed (%s)",
		               static_cast<int> (failVol), std::strerror (failErrno));
		status2_ = eb;
	      }
	    else
	      {
		status2_ = loc ("refresh skipped (sector table read failed)",
		                "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 "
		                "\xea\xb1\xb4\xeb\x84\x88\xeb\x9c\x80 (\xec\x84\xb9\xed\x84\xb0 "
		                "\xed\x85\x8c\xec\x9d\xb4\xeb\xb8\x94 \xec\x9d\xbd\xea\xb8\xb0 "
		                "\xec\x8b\xa4\xed\x8c\xa8)");
	      }
	  }
	else
	  {
	    autoRefresh_ = false;
	    syncHoldGate (workers);
	    forceFull_ = true;
	    status2_ = loc ("refresh failed (out of memory) - auto-refresh paused",
	                    "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 \xec\x8b\xa4\xed\x8c\xa8 "
	                    "(\xeb\xa9\x94\xeb\xaa\xa8\xeb\xa6\xac \xeb\xb6\x80\xec\xa1\xb1) - "
	                    "\xec\x9e\x90\xeb\x8f\x99 \xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 "
	                    "\xec\xa4\x91\xec\xa7\x80");
	  }
      }
    return vols_.count () > 0;
  }

  void
  InteractiveViewer::handleMouseClick (int mx, int my, Volume &vol, WorkerPool &workers, const TerminalGuard &term,
                                       long ovPg, bool &quitOut)
  {
    const auto now = std::chrono::steady_clock::now ();
    const auto dtMs = std::chrono::duration_cast<std::chrono::milliseconds> (now - lastClickTime_).count ();
    if (mx == lastClickX_ && my == lastClickY_ && dtMs <= 400)
      {
	lastClickX_ = lastClickY_ = -1;
	if (!dispatchKey (' ', vol, workers, term, ovPg))
	  {
	    quitOut = true;
	  }
	return;
      }
    lastClickTime_ = now;
    lastClickX_ = mx;
    lastClickY_ = my;

    if (fileViewOn_)
      {
	const int pick = fileList_.hitTest (mx, my);
	if (pick >= 0)
	  {
	    fvSel_ = pick;
	    fvLastCc_ = curY_ * mapw_ + curX_;
	    forceFull_ = true;
	    status2_.clear ();
	    return;
	  }
      }

    const auto &g = drilldown_.geometry ();
    if (panelOn_ && g.x0 > 0 && mx >= g.x0 && mx < g.x0 + ovWCur_ + 4 && my >= g.y0 && my <= g.y1)
      {
	const int ocol = mx - (g.x0 + 2);
	if (ocol < 0 || ocol >= ovWCur_)
	  {
	    return;
	  }
	const int srows = (sectPanel_.rows () > 0) ? sectPanel_.rows () : 2;
	if (my >= g.b1y && my < g.b1y + srows)
	  {
	    const int gws = (sectPanel_.width () > 0) ? sectPanel_.width () : ovWCur_;
	    const int prow = my - g.b1y;
	    const long vis = static_cast<long> (gws) * srows;
	    const long gridTotal = std::max (perPages_, vis);
	    const long pk = static_cast<long> (sectGrid_.base) + static_cast<long> (prow) * gws + ocol;
	    if (sectGrid_.more && prow == srows - 1 && ocol == gws - 1)
	      {
		sectGrid_.base += static_cast<int> (vis);
		if (static_cast<long> (sectGrid_.base) >= gridTotal)
		  {
		    sectGrid_.base = 0;
		  }
		const long cp = sectPanel_.selLo + sectGrid_.base;
		l0PselSect_ = static_cast<DKNSECTS> (cp / kSectNPages);
		ovSectOff_ = 0;
		l0Psel_ = static_cast<int> (cp % kSectNPages);
		l0AnchorPg_ = cp;
		ovFocus_ = 1;
		ovSlot_ = 0;
		forceFull_ = true;
		status2_.clear ();
	      }
	    else if (ocol < gws && pk >= 0 && pk < gridTotal)
	      {
		const long cp = sectPanel_.basePg + static_cast<long> (prow) * gws + ocol;
		if (cp >= 0 && cp < vol.totalPages ()
		    && (sectPanel_.selHi <= sectPanel_.selLo || (cp >= sectPanel_.selLo && cp <= sectPanel_.selHi)))
		  {
		    ovFocus_ = 1;
		    l0PselSect_ = static_cast<DKNSECTS> (cp / kSectNPages);
		    ovSectOff_ = 0;
		    l0Psel_ = static_cast<int> (cp % kSectNPages);
		    l0AnchorPg_ = cp;
		    ovSlot_ = 0;
		    status2_.clear ();
		  }
	      }
	  }
	else if (my >= g.b2y && my < g.b2y + g.b2n)
	  {
	    const int gw = OverlayLayout::gridWidth (ovWCur_);
	    const int bpc = (pagePanel_.bytesPerCell > 0) ? pagePanel_.bytesPerCell : kPageCellBytes;
	    const int total = std::max (1, (vol.userSize () + bpc - 1) / bpc);
	    if (my - g.b2y < g.b2n - 2 && ocol >= 0 && ocol < gw && ovPg >= 0 && vol.isPageAllocated (ovPg))
	      {
		ovFocus_ = 2;
		ovByte_ = std::clamp (pageGrid_.base + (my - g.b2y) * gw + ocol, 0, total - 1);
		status2_.clear ();
	      }
	    else if (my - g.b2y >= g.b2n - 2 && ovPg >= 0 && vol.isPageAllocated (ovPg) && pagePanel_.bytesPerCell > 0)
	      {
		const int grid = (g.b2n > 2) ? (g.b2n - 2) : 1;
		const int step = grid * gw;
		pageGrid_.base = pageGrid_.more ? (pageGrid_.base + step) : 0;
		if (pageGrid_.base >= total)
		  {
		    pageGrid_.base = 0;
		  }
		ovByte_ = std::clamp (pageGrid_.base, 0, total - 1);
		ovFocus_ = 2;
		forceFull_ = true;
		status2_.clear ();
	      }
	  }
	else if (my >= g.b3y && my < g.b3y + std::max (1, g.b3n) && ovPg >= 0 && vol.isPageAllocated (ovPg))
	  {
	    ovFocus_ = 3;
	    ovSlot_ = g.slotBase + (my - g.b3y) * OverlayLayout::gridWidth (ovWCur_) + ocol;
	    status2_.clear ();
	  }
	return;
      }

    const int row = my - 5;
    const int col = mx - 3;
    const int cell = row * mapw_ + col;
    const long nvalid = (vol.totalPages () + perPages_ - 1) / perPages_;
    if (row >= 0 && row < maph_ && col >= 0 && col < mapw_ && cell < nvalid)
      {
	curX_ = col;
	curY_ = row;
	ovSectOff_ = 0;
	status2_.clear ();
      }
  }

  int
  InteractiveViewer::readEscapeBytes (const TerminalGuard &term, unsigned char *seq, int cap) const
  {
    int n = 0;
    struct termios t2 = term.rawMode ();
    t2.c_cc[VMIN] = 0;
    t2.c_cc[VTIME] = 2;
    tcsetattr (0, TCSANOW, &t2);
    while (n < cap - 1)
      {
	ssize_t rr = 0;
	do
	  {
	    rr = read (0, &seq[n], 1);
	  }
	while (rr < 0 && errno == EINTR);
	if (rr <= 0)
	  {
	    break;
	  }
	n++;
	if (n >= 2 && seq[0] == '[' && seq[n - 1] >= 0x40 && seq[n - 1] <= 0x7e)
	  {
	    break;
	  }
	if (n == 2 && seq[0] == 'O')
	  {
	    seq[0] = '[';
	    break;
	  }
	if (n == 1 && seq[0] != '[' && seq[0] != 'O')
	  {
	    break;
	  }
      }
    tcsetattr (0, TCSANOW, &term.rawMode ());
    seq[n] = '\0';
    return n;
  }

  void
  InteractiveViewer::handleBareEscape ()
  {
    /* Bare ESC never quits the tool (use 'q' to quit): close active overlay/view. */
    if (fileViewOn_)
      {
	fileViewOn_ = false;
	highlight_.focusFile = -1;
	forceFull_ = true;
	status2_.clear ();
	return;
      }
    if (panelOn_)
      {
	panelOn_ = false;
	ovFocus_ = 0;
	forceFull_ = true;
	status2_ = loc ("drill-down overlay OFF (space = step into it)",
	                "\xeb\x93\x9c\xeb\xa6\xb4\xeb\x8b\xa4\xec\x9a\xb4 "
	                "\xec\x98\xa4\xeb\xb2\x84\xeb\xa0\x88\xec\x9d\xb4 OFF (space = "
	                "\xeb\x82\xb4\xeb\xb6\x80 \xed\x8f\xac\xec\xbb\xa4\xec\x8a\xa4)");
	return;
      }
    if (highlight_.chain.volid >= 0)
      {
	highlight_.chain.clear ();
	forceFull_ = true;
	status2_ = loc ("chain view off", "\xec\xb2\xb4\xec\x9d\xb8 \xeb\xb7\xb0 \xed\x95\xb4\xec\xa0\x9c");
      }
  }

  void
  InteractiveViewer::handleArrowInSectorBox (int delta)
  {
    const int np = l0Psel_ + delta;
    if (sectPanel_.selHi > sectPanel_.selLo)
      {
	const long curSect = (l0AnchorPg_ >= 0) ? (l0AnchorPg_ / kSectNPages) : (sectPanel_.basePg / kSectNPages);
	const long want = curSect * kSectNPages + np;
	if (want < sectPanel_.selLo || want > sectPanel_.selHi)
	  {
	    ovSlot_ = 0;
	    status2_.clear ();
	    return;
	  }
      }
    if (np < 0 && (ovSectOff_ > 0 || l0PselSect_ > 0))
      {
	if (ovSectOff_ > 0)
	  {
	    ovSectOff_--;
	  }
	else
	  {
	    l0PselSect_--;
	  }
	l0Psel_ = np + kSectNPages;
      }
    else if (np >= kSectNPages)
      {
	ovSectOff_++;
	l0Psel_ = np - kSectNPages;
      }
    else if (np >= 0)
      {
	l0Psel_ = np;
      }
    ovSlot_ = 0;
    status2_.clear ();
  }

  void
  InteractiveViewer::handleArrowInPageBox (int delta, const Volume &vol)
  {
    const int gw = OverlayLayout::gridWidth (ovWCur_);
    const int grid2 = (drilldown_.geometry ().b2n > 2) ? (drilldown_.geometry ().b2n - 2) : 1;
    const int vis = grid2 * gw;
    const int bpc = (pagePanel_.bytesPerCell > 0) ? pagePanel_.bytesPerCell : kPageCellBytes;
    const int total2 = std::max (1, (vol.userSize () + bpc - 1) / bpc);
    ovByte_ = std::clamp (ovByte_ + delta, 0, total2 - 1);
    if (ovByte_ < pageGrid_.base)
      {
	pageGrid_.base = (ovByte_ / gw) * gw;
	forceFull_ = true;
      }
    else if (ovByte_ >= pageGrid_.base + vis)
      {
	pageGrid_.base = ((ovByte_ - vis) / gw + 1) * gw;
	forceFull_ = true;
      }
    status2_.clear ();
  }

  void
  InteractiveViewer::handleArrowInDrilldown (int dx, int dy, const Volume &vol)
  {
    if (ovFocus_ == 1)
      {
	const int gw1 = (sectPanel_.width () > 0) ? sectPanel_.width () : ovWCur_;
	handleArrowInSectorBox (dx + dy * gw1);
      }
    else if (ovFocus_ == 2)
      {
	handleArrowInPageBox (dx + dy * OverlayLayout::gridWidth (ovWCur_), vol);
      }
    else if (ovFocus_ == 3)
      {
	ovSlot_ = std::max (0, ovSlot_ + dx + dy * ovWCur_);
	if (drilldown_.geometry ().nsl > 0 && ovSlot_ >= drilldown_.geometry ().nsl)
	  {
	    ovSlot_ = drilldown_.geometry ().nsl - 1;
	  }
	status2_.clear ();
      }
  }

  void
  InteractiveViewer::handleArrowOnMap (int dx, int dy, const Volume &vol)
  {
    const long nvalid = (vol.totalPages () + perPages_ - 1) / perPages_;
    const int nx = curX_ + dx;
    const int ny = curY_ + dy;
    if (nx >= 0 && nx < mapw_ && ny >= 0 && ny < maph_ && static_cast<long> (ny) * mapw_ + nx < nvalid)
      {
	curX_ = nx;
	curY_ = ny;
      }
    ovSectOff_ = 0;
    status2_.clear ();
  }

  bool
  InteractiveViewer::handleMouseEscape (const char *seq, Volume &vol, WorkerPool &workers, const TerminalGuard &term,
                                          long ovPg)
  {
    int btn = 0, mx = 0, my = 0;
    if (std::sscanf (seq, "[<%d;%d;%dM", &btn, &mx, &my) != 3
        || (btn & 0x40) != 0 || (btn & 0x20) != 0 || (btn & 3) != 0)
      {
	return true;
      }
    bool quit = false;
    handleMouseClick (mx, my, vol, workers, term, ovPg, quit);
    return !quit;
  }

  bool
  InteractiveViewer::handleEscapeSeq (Volume &vol, WorkerPool &workers, const TerminalGuard &term, long ovPg)
  {
    unsigned char seq[40];
    const int n = readEscapeBytes (term, seq, static_cast<int> (sizeof (seq)));
    if (n == 0)
      {
	handleBareEscape ();
	return true;
      }
    if (seq[0] == '[' && seq[1] == '<' && seq[n - 1] == 'm')
      {
	skipRedrawOnce_ = true;
	return true;
      }
    if (seq[0] == '[' && seq[1] == '<' && seq[n - 1] == 'M')
      {
	return handleMouseEscape (reinterpret_cast<const char *> (seq), vol, workers, term, ovPg);
      }
    if (seq[0] != '[' || seq[1] < 'A' || seq[1] > 'D')
      {
	return true;
      }
    const DirDelta &d = kArrowDelta[seq[1] - 'A'];
    if (panelOn_ && ovFocus_ >= 1 && ovFocus_ <= 3)
      {
	handleArrowInDrilldown (d.dx, d.dy, vol);
      }
    else if (fileViewOn_ && d.dy != 0)
      {
	fvSel_ = std::clamp (fvSel_ + d.dy, 0, std::max (0, fileList_.count () - 1));
	forceFull_ = true;
	status2_.clear ();
      }
    else
      {
	handleArrowOnMap (d.dx, d.dy, vol);
      }
    return true;
  }

  void
  InteractiveViewer::stepVolume (int delta)
  {
    const int n = vols_.count ();
    for (int k = 0; k < n; k++)
      {
	vi_ = (vi_ + n + delta) % n;
	if (opts_.volFilter.isSelected (vols_.at (vi_).volId ()))
	  {
	    break;
	  }
      }
    l0PselCell_ = -1;
    l0PselSect_ = 0;
    l0Psel_ = 0;
    l0AnchorPg_ = -1;
    ovSectOff_ = 0;
    ovAnchorPg_ = -1;
    ovSlot_ = 0;
    ovByte_ = 0;
    sectGrid_.base = 0;
    pageGrid_.base = 0;
    fvLastCc_ = -1;
    ovFocus_ = panelOn_ ? 1 : 0;
    forceFull_ = true;
    status2_ = loc ("click a cell to inspect it",
                    "\xec\x85\x80\xec\x9d\x84 "
                    "\xed\x81\xb4\xeb\xa6\xad\xed\x95\x98\xeb\xa9\xb4 "
                    "\xec\x83\x81\xec\x84\xb8\xea\xb0\x80 "
                    "\xed\x91\x9c\xec\x8b\x9c\xeb\x90\xa9\xeb\x8b\x88\xeb\x8b\xa4");
  }

  bool
  InteractiveViewer::keyQuit (const KeyContext &)
  {
    return false;
  }

  bool
  InteractiveViewer::keyNextVolume (const KeyContext &)
  {
    stepVolume (1);
    return true;
  }

  bool
  InteractiveViewer::keyPrevVolume (const KeyContext &)
  {
    stepVolume (-1);
    return true;
  }

  bool
  InteractiveViewer::keyEscape (const KeyContext &ctx)
  {
    return handleEscapeSeq (ctx.vol, ctx.workers, ctx.term, ctx.ovPg);
  }

  bool
  InteractiveViewer::keyDrilldownBack (const KeyContext &)
  {
    if (!panelOn_ || ovFocus_ < 1 || ovFocus_ > 3)
      {
	return true;
      }
    const int next = kBackFocus[ovFocus_];
    ovFocus_ = next;
    forceFull_ = true;
    if (next == 0)
      {
	status2_ = loc ("back to map",
	                "\xec\xa7\x80\xeb\x8f\x84 "
	                "\xed\x8f\xac\xec\xbb\xa4\xec\x8a\xa4\xeb\xa1"
	                "\x9c \xeb\xb3\xb5\xea\xb7\x80");
      }
    else
      {
	status2_.clear ();
      }
    return true;
  }

  bool
  InteractiveViewer::keySpace (const KeyContext &ctx)
  {
    if (panelOn_ && ovFocus_ >= 1 && ctx.ovPg >= 0 && !ctx.vol.isPageAllocated (ctx.ovPg))
      {
	status2_ = loc ("empty page - nothing to drill into (pick an allocated page)",
	                "\xeb\xb9\x88 \xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 \xe2\x80\x94 "
	                "\xeb\x8d\x94 \xeb\x93\xa4\xec\x96\xb4\xea\xb0\x88 "
	                "\xeb\x82\xb4\xec\x9a\xa9\xec\x9d\xb4 "
	                "\xec\x97\x86\xec\x8a\xb5\xeb\x8b\x88\xeb\x8b\xa4 "
	                "(\xed\x95\xa0\xeb\x8b\xb9\xeb\x90\x9c "
	                "\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80\xeb\xa5\xbc "
	                "\xec\x84\xa0\xed\x83\x9d\xed\x95\x98\xec\x84\xb8\xec\x9a\x94)");
	return true;
      }
    if (fileViewOn_)
      {
	if (!fileList_.empty () && perPages_ > 0)
	  {
	    const long jc = fileList_.row (fvSel_).firstSect * kSectNPages / perPages_;
	    curY_ = static_cast<int> (jc / mapw_);
	    curX_ = static_cast<int> (jc % mapw_);
	    fvLastCc_ = curY_ * mapw_ + curX_;
	    forceFull_ = true;
	    status2_.clear ();
	  }
	return true;
      }
    const int cur = panelOn_ ? ovFocus_ : 0;
    if (!ovLive_.empty () && cur <= 1)
      {
	ovPin_ = ovLive_;
      }
    panelOn_ = true;
    ovFocus_ = kNextFocus[cur];
    if (ovFocus_ == 3)
      {
	ovSlot_ = (pagePanel_.isOvfPage && pagePanel_.ovfChunkIndex >= 0) ? pagePanel_.ovfChunkIndex : 0;
      }
    forceFull_ = true;
    static constexpr const char *const kFocusEn[4] = {
      "back to map",
      "overlay: arrows pick a page, space = deeper (page > slots), bksp = back",
      "",
      ""
    };
    static constexpr const char *const kFocusKo[4] = {
      "\xec\xa7\x80\xeb\x8f\x84 \xed\x8f\xac\xec\xbb\xa4\xec\x8a\xa4\xeb\xa1\x9c \xeb\xb3\xb5\xea\xb7\x80",
      "\xec\x98\xa4\xeb\xb2\x84\xeb\xa0\x88\xec\x9d\xb4: \xed\x99\x94\xec\x82\xb4\xed\x91\x9c=\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 \xec\x84\xa0\xed\x83\x9d, space=\xeb\x8d\x94 \xea\xb9\x8a\xec\x9d\xb4(\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80>\xec\x8a\xac\xeb\xa1\xaf), bksp=\xeb\x92\xa4\xeb\xa1\x9c",
      "",
      ""
    };
    status2_ = loc (kFocusEn[ovFocus_], kFocusKo[ovFocus_]);
    return true;
  }

  bool
  InteractiveViewer::keyRefresh (const KeyContext &ctx)
  {
    return handleRefreshKey (ctx.workers);
  }

  void
  InteractiveViewer::syncHoldGate (WorkerPool &workers)
  {
    const bool gate = isHoldGateActive ();
    const bool wasHold = hold_.load (std::memory_order_relaxed);
    const std::string prevState = proc_.serverStateName ();
    const std::string prevUtil = proc_.snapshot ().util;
    proc_.scan (opts_.dbName, vols_.vinfPath (), vols_.logInfo ().release, vols_.activeLogPath ());
    bool newHold = false;
    if (gate)
      {
	std::string hr;
	const bool h = proc_.holdReason (hr);
	if (!h)
	  {
	    holdOverride_ = false;
	  }
	newHold = h && !holdOverride_;
      }
    else
      {
	holdOverride_ = false;
	newHold = false;
      }
    hold_.store (newHold, std::memory_order_relaxed);
    if (wasHold && !newHold)
      {
	workers.wakeWorkerA ();
      }
    if (wasHold != newHold || prevState != proc_.serverStateName () || prevUtil != proc_.snapshot ().util)
      {
	forceFull_ = true;
      }
  }

  bool
  InteractiveViewer::keyAutoRefresh (const KeyContext &ctx)
  {
    if (discovery_.isScanActive ())
      {
	char sb[64];
	const int pct = (discovery_.scanTotal () > 0)
	    ? static_cast<int> (100 * discovery_.scanProbed () / discovery_.scanTotal ())
	    : 0;
	std::snprintf (sb, sizeof (sb), "initial scan in progress (%d%%)", pct);
	status2_ = sb;
	return true;
      }
    const bool prevGate = isHoldGateActive ();
    autoRefresh_ = !autoRefresh_;
    nextAutoRefresh_ = std::chrono::steady_clock::now () + std::chrono::seconds (opts_.tickSec);
    if (isHoldGateActive () != prevGate)
      {
	syncHoldGate (ctx.workers);
      }
    char sb[96];
    std::snprintf (sb, sizeof (sb),
                   loc ("auto-refresh %s (%ds)",
                        "\xec\x9e\x90\xeb\x8f\x99 "
                        "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0"
                        "\xec\xb9\xa8 %s (%d\xec\xb4\x88)"),
                   autoRefresh_ ? "ON" : "OFF", opts_.tickSec);
    status2_ = sb;
    return true;
  }

  void
  InteractiveViewer::refreshLiveDiagnostics ()
  {
    const bool scanActive = discovery_.isScanActive ();
    INT16 failVol = -1;
    int failErrno = 0;
    const bool hasIoFail = discovery_.lastRefreshIoFail (failVol, failErrno);
    if (scanActive)
      {
	lastDiagFindings_.clear ();
	lastDiagNotes_.clear ();
	lastDiagCount_ = (permInodeChanged_ ? 1 : 0) + (vols_.fdPinOverflowCount () > 0 ? 1 : 0) + (hasIoFail ? 1 : 0);
      }
    else
      {
	long dupClaims = 0;
	INT16 dupVol = -1;
	DKNSECTS dupSect = -1;
	discovery_.dupSectorSnapshot (dupClaims, dupVol, dupSect);
	const DiagnosticReport rep = DiagnosticsEngine::evaluate (opts_, vols_, files_, bufmap_, inspector_,
	                                                          discovery_.sweepLeft (), dupClaims, dupVol, dupSect);
	lastDiagFindings_ = rep.findings;
	lastDiagNotes_ = rep.notes;
	lastDiagCount_ = static_cast<int> (lastDiagFindings_.size ()) + (permInodeChanged_ ? 1 : 0)
	    + (vols_.fdPinOverflowCount () > 0 ? 1 : 0) + (hasIoFail ? 1 : 0);
      }
    lastDiagRefreshGen_ = refreshGen_.load (std::memory_order_acquire);
    lastDiagSliceGen_ = discovery_.scanSliceGen ();
    lastDiagVolCount_ = vols_.count ();
    lastDiagScanActive_ = scanActive;
  }

  bool
  InteractiveViewer::keyDiagnostics (const KeyContext &ctx)
  {
    refreshLiveDiagnostics ();
    proc_.scan (opts_.dbName, vols_.vinfPath (), vols_.logInfo ().release, vols_.activeLogPath ());
    std::vector<std::string> lines;
    lines.emplace_back ("=== Server & Monitor Status ===");
    if (vols_.hasUnsupportedSelected (opts_.volFilter))
      {
	lines.emplace_back ("  warning: " + vols_.unsupportedBannerSelected (opts_.volFilter));
      }
    lines.emplace_back ("  server: " + proc_.serverStateDescription (vols_.logInfo ().shutdownState));
    if (io_.state () == 1)
      {
	char ib[128];
	std::snprintf (ib, sizeof (ib), "  disk: %s util %.1f%% (busy=%s)", io_.deviceName ().c_str (), io_.utilPct (),
	               io_.isBusy () ? "yes" : "no");
	lines.emplace_back (ib);
      }
    std::string hr;
    if (proc_.holdReason (hr))
      {
	const char *sfx = holdOverride_ ? " (overridden by r)" : (isHoldGateActive () ? "" : " (gate off - not pausing)");
	lines.emplace_back ("  hold: " + hr + sfx);
      }
    if (vols_.fdPinOverflowCount () > 0)
      {
	char fb[128];
	std::snprintf (fb, sizeof (fb),
	               "  notice: %d volume(s) exceeded RLIMIT_NOFILE pin budget (using safe short-lived pread)",
	               vols_.fdPinOverflowCount ());
	lines.emplace_back (fb);
      }
    if (permInodeChanged_)
      {
	lines.emplace_back ("  warning: permanent volume file replaced on disk (inode changed) - restart viewer");
      }
    INT16 failVol = -1;
    int failErrno = 0;
    const bool hasIoFail = discovery_.lastRefreshIoFail (failVol, failErrno);
    if (hasIoFail)
      {
	char eb[128];
	std::snprintf (eb, sizeof (eb), "  warning: last refresh skipped vol %d sector table (%s)",
	               static_cast<int> (failVol), std::strerror (failErrno));
	lines.emplace_back (eb);
      }
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &v = vols_.at (vi);
	const auto &vr = v.read ();
	long uvCount = 0;
	const size_t lim = std::min<size_t> (static_cast<size_t> (v.nSectTotal ()), vr.ownerUnverified.size ());
	for (size_t sid = 0; sid < lim; sid++)
	  {
	    if (vr.ownerUnverified[sid] != 0)
	      {
		uvCount++;
	      }
	  }
	if (uvCount > 0)
	  {
	    char ub[128];
	    std::snprintf (ub, sizeof (ub),
	                   "  notice: vol %d has %ld unverified owner sector(s) (header volume skipped)",
	                   static_cast<int> (v.volId ()), uvCount);
	    lines.emplace_back (ub);
	  }
      }
    lines.emplace_back ("");
    lines.emplace_back ("=== Integrity Findings ===");
    if (lastDiagFindings_.empty () && !permInodeChanged_ && !hasIoFail)
      {
	lines.emplace_back (discovery_.isScanActive () ? "  (none yet - initial scan still running)"
	                                              : "  none (all checked invariants passed)");
      }
    else
      {
	for (const auto &it : lastDiagFindings_)
	  {
	    lines.emplace_back ("  - " + it.humanLine);
	  }
      }
    if (!lastDiagNotes_.empty ())
      {
	lines.emplace_back ("");
	lines.emplace_back ("=== Notes ===");
	for (const auto &it : lastDiagNotes_)
	  {
	    lines.emplace_back ("  - " + it.humanLine);
	  }
      }

    ctx.workers.endUiRead ();
    HelpPager::runLines (lines, loc ("Live Diagnostics [!]", "\xeb\xac\xb4\xea\xb2\xb0\xec\x84\xb1 \xec\xa7\x84\xeb\x8b\xa8 [!]"));
    ctx.workers.beginUiRead ();
    forceFull_ = true;
    return true;
  }

  bool
  InteractiveViewer::keyHelp (const KeyContext &ctx)
  {
    ctx.workers.endUiRead ();
    HelpPager::run (fileViewOn_);
    ctx.workers.beginUiRead ();
    forceFull_ = true;
    return true;
  }

  bool
  InteractiveViewer::keyToggleDrilldown (const KeyContext &)
  {
    if (fileViewOn_)
      {
	fileViewOn_ = false;
	highlight_.focusFile = -1;
      }
    panelOn_ = !panelOn_;
    ovFocus_ = panelOn_ ? 1 : 0;
    forceFull_ = true;
    char sb[128];
    std::snprintf (sb, sizeof (sb),
                   loc ("drill-down overlay %s (space = step into it)",
                        "\xeb\x93\x9c\xeb\xa6\xb4\xeb\x8b\xa4\xec\x9a\xb4 "
                        "\xec\x98\xa4\xeb\xb2\x84\xeb\xa0\x88\xec\x9d\xb4 %s (space = "
                        "\xeb\x82\xb4\xeb\xb6\x80 \xed\x8f\xac\xec\xbb\xa4\xec\x8a\xa4)"),
                   panelOn_ ? "ON" : "OFF");
    status2_ = sb;
    return true;
  }

  bool
  InteractiveViewer::keyPanelPageStep (const KeyContext &ctx)
  {
    const long p0 = static_cast<long> (curY_ * mapw_ + curX_) * perPages_;
    if (!panelOn_ || p0 >= ctx.vol.totalPages ())
      {
	return true;
      }
    const DKNSECTS psect = static_cast<DKNSECTS> (p0 / kSectNPages);
    const uint64_t bm = ctx.vol.read ().pagebm[static_cast<size_t> (psect)];
    const int step = (ctx.ch == ']') ? 1 : (kSectNPages - 1);
    ovSectOff_ = 0;
    if (psect != l0PselSect_)
      {
	l0Psel_ = (bm != 0) ? __builtin_ctzll (bm) : 0;
	l0PselSect_ = psect;
      }
    else if (bm != 0)
      {
	for (int k = 0; k < kSectNPages; k++)
	  {
	    l0Psel_ = (l0Psel_ + step) % kSectNPages;
	    if ((bm >> l0Psel_) & 1)
	      {
		break;
	      }
	  }
      }
    char sb[64];
    std::snprintf (sb, sizeof (sb), "panel page: %ld", static_cast<long> (psect) * kSectNPages + l0Psel_);
    status2_ = sb;
    return true;
  }

  bool
  InteractiveViewer::keyFocusDigit (const KeyContext &ctx)
  {
    if (!panelOn_)
      {
	return true;
      }
    if (ctx.ch >= '2' && ctx.ovPg >= 0 && !ctx.vol.isPageAllocated (ctx.ovPg))
      {
	status2_ = loc ("empty page - nothing to drill into (pick an allocated page)",
	                "\xeb\xb9\x88 \xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 \xe2\x80\x94 "
	                "\xeb\x8d\x94 \xeb\x93\xa4\xec\x96\xb4\xea\xb0\x88 "
	                "\xeb\x82\xb4\xec\x9a\xa9\xec\x9d\xb4 "
	                "\xec\x97\x86\xec\x8a\xb5\xeb\x8b\x88\xeb\x8b\xa4 "
	                "(\xed\x95\xa0\xeb\x8b\xb9\xeb\x90\x9c "
	                "\xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80\xeb\xa5\xbc "
	                "\xec\x84\xa0\xed\x83\x9d\xed\x95\x98\xec\x84\xb8\xec\x9a\x94)");
	return true;
      }
    if (!ovLive_.empty () && ovFocus_ <= 1 && (ctx.ch - '0') >= 2)
      {
	ovPin_ = ovLive_;
      }
    ovFocus_ = ctx.ch - '0';
    if (ovFocus_ == 3)
      {
	ovSlot_ = (pagePanel_.isOvfPage && pagePanel_.ovfChunkIndex >= 0) ? pagePanel_.ovfChunkIndex : 0;
      }
    forceFull_ = true;
    status2_.clear ();
    return true;
  }

  namespace
  {
    int
    findHeapByClassOid (const FileRegistry &files, const OID &clsOid) noexcept
    {
      if (OID_ISNULL (&clsOid))
	{
	  return -1;
	}
      for (int i = 0; i < files.count (); i++)
	{
	  if (!files[i].isTombstone () && FileTypeInfo::objectRole (files[i].ftype) == 0
	      && OID_EQ (&files[i].classOid, &clsOid))
	    {
	      return i;
	    }
	}
      return -1;
    }
  } // namespace

  int
  InteractiveViewer::resolveHeapAtSelection (const Volume &vol, long ovPg) const noexcept
  {
    long tsect = (panelOn_ && ovFocus_ >= 1 && ovPg >= 0) ? (ovPg / kSectNPages) : -1;
    if (tsect < 0)
      {
	const long p0 = static_cast<long> (curY_ * mapw_ + curX_) * perPages_;
	const long s1 = std::min (static_cast<long> (vol.nSectTotal () - 1), (p0 + perPages_ - 1) / kSectNPages);
	for (long s = p0 / kSectNPages; p0 < vol.totalPages () && s <= s1; s++)
	  {
	    if (vol.read ().owner[static_cast<size_t> (s)] >= 0)
	      {
		tsect = s;
		break;
	      }
	  }
      }
    const int tf = (tsect >= 0 && tsect < vol.nSectTotal ()) ? vol.read ().owner[static_cast<size_t> (tsect)] : -1;
    if (tf < 0 || tf >= files_.count ())
      {
	return -1;
      }
    return (FileTypeInfo::objectRole (files_[tf].ftype) == 0)
               ? tf
               : findHeapByClassOid (files_, files_[tf].classOid);
  }

  bool
  InteractiveViewer::keyChainView (const KeyContext &ctx)
  {
    if (highlight_.chain.volid >= 0)
      {
	highlight_.chain.clear ();
	forceFull_ = true;
	status2_ = loc ("chain view off", "\xec\xb2\xb4\xec\x9d\xb8 \xeb\xb7\xb0 \xed\x95\xb4\xec\xa0\x9c");
	return true;
      }
    const int tf = resolveHeapAtSelection (ctx.vol, ctx.ovPg);
    if (tf >= 0)
      {
	highlight_.chain = inspector_.walkLogicalHeapChain (files_[tf], ctx.vol);
	forceFull_ = true;
	status2_ = highlight_.chain.summary;
	return true;
      }
    status2_ = loc ("chain view: put the cursor on a heap-owned cell first",
                    "\xec\xb2\xb4\xec\x9d\xb8 \xeb\xb7\xb0: \xed\x9e\x99 "
                    "\xec\x86\x8c\xec\x9c\xa0 \xec\x85\x80\xec\x97\x90 "
                    "\xec\xbb\xa4\xec\x84\x9c\xeb\xa5\xbc \xeb\x91\x90\xea\xb3\xa0 "
                    "\xeb\x88\x84\xeb\xa5\xb4\xec\x84\xb8\xec\x9a\x94");
    return true;
  }

  bool
  InteractiveViewer::keyFileView (const KeyContext &ctx)
  {
    fileViewOn_ = !fileViewOn_;
    if (fileViewOn_)
      {
	fvSyncPg_ = (panelOn_ && ovFocus_ >= 1) ? ctx.ovPg : -1;
	panelOn_ = false;
	ovFocus_ = 0;
	fvSel_ = 0;
	fvLastCc_ = -1;
      }
    else
      {
	highlight_.focusFile = -1;
      }
    forceFull_ = true;
    status2_.clear ();
    return true;
  }

  bool
  InteractiveViewer::keyToggleAscii (const KeyContext &)
  {
    asciiFrame_ = !asciiFrame_;
    forceFull_ = true;
    status2_ = asciiFrame_ ? loc ("ASCII borders (for terminals that draw box glyphs "
                                  "double-width)",
                                  "ASCII \xed\x85\x8c\xeb\x91\x90\xeb\xa6\xac "
                                  "(\xeb\xb0\x95\xec\x8a\xa4 "
                                  "\xea\xb8\x80\xeb\xa6\xac\xed\x94\x84\xea\xb0\x80 "
                                  "2\xed\x8f\xad\xec\x9c\xbc\xeb\xa1\x9c "
                                  "\xea\xb9\xa8\xec\xa7\x80\xeb\x8a\x94 "
                                  "\xed\x84\xb0\xeb\xaf\xb8\xeb\x84\x90\xec\x9a\xa9)")
                           : loc ("unicode borders",
                                  "\xec\x9c\xa0\xeb\x8b\x88\xec\xbd\x94\xeb\x93\x9c "
                                  "\xed\x85\x8c\xeb\x91\x90\xeb\xa6\xac");
    return true;
  }

  bool
  InteractiveViewer::keyToggleLang (const KeyContext &)
  {
    langKo_ = !langKo_;
    forceFull_ = true;
    status2_ = langKo_ ? "\xed\x95\x9c\xea\xb8\x80 \xed\x91\x9c\xec\x8b\x9c\xeb\xa1\x9c "
                         "\xec\xa0\x84\xed\x99\x98 (l = English)"
                       : "English UI (l = \xed\x95\x9c\xea\xb8\x80)";
    return true;
  }

  bool
  InteractiveViewer::keyToggleBufmap (const KeyContext &ctx)
  {
    if (!bufmap_.hasPath ())
      {
	status2_ = loc ("no buffer-pool snapshot: start with --bufmap FILE (written by "
	                "cub_top --bcb-dump FILE)",
	                "\xeb\xb2\x84\xed\x8d\xbc\xed\x92\x80 "
	                "\xec\x8a\xa4\xeb\x83\x85\xec\x83\xb7 \xec\x97\x86\xec\x9d\x8c: "
	                "--bufmap FILE \xeb\xa1\x9c \xec\x8b\x9c\xec\x9e\x91 (cub_top "
	                "--bcb-dump FILE \xea\xb0\x80 \xec\x83\x9d\xec\x84\xb1)");
	return true;
      }
    const bool prevGate = isHoldGateActive ();
    const bool on = bufmap_.toggle ();
    if (on)
      {
	(void)bufmap_.reloadIfChanged (vols_);
      }
    if (isHoldGateActive () != prevGate)
      {
	syncHoldGate (ctx.workers);
      }
    forceFull_ = true;
    status2_ = std::string (loc ("buffer-pool layer",
                                 "\xeb\xb2\x84\xed\x8d\xbc\xed\x92\x80 "
                                 "\xeb\xa0\x88\xec\x9d\xb4\xec\x96\xb4"))
        + (on ? (" ON - " + bufmap_.summary ()) : " OFF");
    return true;
  }

  bool
  InteractiveViewer::keyToggleCursor (const KeyContext &)
  {
    cursorBorder_ = !cursorBorder_;
    forceFull_ = true;
    char sb[192];
    std::snprintf (sb, sizeof (sb),
                   loc ("cursor style: %s", "\xec\xbb\xa4\xec\x84\x9c \xed\x91\x9c\xec\x8b\x9c: %s"),
                   cursorBorder_ ? loc ("border highlight (residency shade stays visible)",
                                        "\xed\x85\x8c\xeb\x91\x90\xeb\xa6\xac "
                                        "\xea\xb0\x95\xec\xa1\xb0 "
                                        "(\xeb\xa0\x88\xec\xa7\x80\xeb\x8d\x98\xec\x8b\x9c "
                                        "\xec\x9d\x8c\xec\x98\x81\xec\x9d\xb4 "
                                        "\xea\xb7\xb8\xeb\x8c\x80\xeb\xa1\x9c "
                                        "\xeb\xb3\xb4\xec\x9d\xb8\xeb\x8b\xa4)")
                                 : loc ("orange highlight (classic)",
                                        "\xec\xa3\xbc\xed\x99\xa9 \xea\xb0\x95\xec\xa1\xb0 "
                                        "(\xec\xa2\x85\xeb\x9e\x98 \xeb\xb0\xa9\xec\x8b\x9d)"));
    status2_ = sb;
    return true;
  }

  bool
  InteractiveViewer::keyToggleResidency (const KeyContext &ctx)
  {
    const bool prevGate = isHoldGateActive ();
    opts_.residency = !opts_.residency;
    if (!opts_.residency)
      {
	residRequestedVi_ = -1;
	residRequestedNSect_ = 0;
      }
    else if (ctx.workers.isStarted ())
      {
	residRequestedVi_ = vi_;
	residRequestedNSect_ = ctx.vol.nSectTotal ();
	ctx.workers.requestResidency (vi_);
      }
    else
      {
	(void)ctx.vol.readResidency ();
      }
    if (isHoldGateActive () != prevGate)
      {
	syncHoldGate (ctx.workers);
      }
    sectPanel_.invalidateCache ();
    pagePanel_.invalidateCache ();
    forceFull_ = true;
    char sb[160];
    std::snprintf (sb, sizeof (sb),
                   loc ("residency mode %s (background shade = memory-resident)",
                        "\xec\xba\x90\xec\x8b\x9c \xec\x83\x81\xec\xa3\xbc "
                        "\xed\x91\x9c\xec\x8b\x9c %s (\xeb\xb0\xb0\xea\xb2\xbd "
                        "\xec\x9d\x8c\xec\x98\x81 = "
                        "\xeb\xa9\x94\xeb\xaa\xa8\xeb\xa6\xac\xec\x97\x90 "
                        "\xec\x9e\x88\xec\x9d\x8c)"),
                   opts_.residency ? "ON" : "OFF");
    status2_ = sb;
    return true;
  }

  const std::array<InteractiveViewer::KeyHandler, 256> &
  InteractiveViewer::keyTable () noexcept
  {
    static const std::array<KeyHandler, 256> kTable = [] () {
      std::array<KeyHandler, 256> t{};
      auto bind = [&] (unsigned char k, KeyHandler fn) { t[k] = fn; };
      auto bindPair = [&] (unsigned char a, unsigned char b, KeyHandler fn) { t[a] = fn; t[b] = fn; };
      bindPair ('q', 'Q', &InteractiveViewer::keyQuit);
      bindPair ('>', '.', &InteractiveViewer::keyNextVolume);
      bindPair ('<', ',', &InteractiveViewer::keyPrevVolume);
      bind (0x1b, &InteractiveViewer::keyEscape);
      bindPair (0x7f, 0x08, &InteractiveViewer::keyDrilldownBack);
      bind (' ', &InteractiveViewer::keySpace);
      bindPair ('r', 'R', &InteractiveViewer::keyRefresh);
      bindPair ('a', 'A', &InteractiveViewer::keyAutoRefresh);
      bindPair ('h', 'H', &InteractiveViewer::keyHelp);
      bind ('!', &InteractiveViewer::keyDiagnostics);
      bind ('\t', &InteractiveViewer::keyToggleDrilldown);
      bindPair ('[', ']', &InteractiveViewer::keyPanelPageStep);
      bind ('1', &InteractiveViewer::keyFocusDigit);
      bind ('2', &InteractiveViewer::keyFocusDigit);
      bind ('3', &InteractiveViewer::keyFocusDigit);
      bindPair ('p', 'P', &InteractiveViewer::keyChainView);
      bindPair ('f', 'F', &InteractiveViewer::keyFileView);
      bindPair ('g', 'G', &InteractiveViewer::keyToggleAscii);
      bindPair ('l', 'L', &InteractiveViewer::keyToggleLang);
      bindPair ('b', 'B', &InteractiveViewer::keyToggleBufmap);
      bindPair ('c', 'C', &InteractiveViewer::keyToggleCursor);
      bindPair ('m', 'M', &InteractiveViewer::keyToggleResidency);
      return t;
    } ();
    return kTable;
  }

  bool
  InteractiveViewer::dispatchKey (unsigned char ch, Volume &vol, WorkerPool &workers, const TerminalGuard &term,
                                  long ovPg)
  {
    if (vols_.count () <= 0)
      {
	return false;
      }
    const KeyHandler fn = keyTable ()[ch];
    if (fn == nullptr)
      {
	return true;
      }
    const KeyContext ctx{ ch, vol, workers, term, ovPg };
    return (this->*fn) (ctx);
  }

  InteractiveViewer::PollPlan
  InteractiveViewer::computePollPlan (const WorkerPool &workers) const
  {
    const auto now = std::chrono::steady_clock::now ();
    const bool isHeld = hold_.load (std::memory_order_relaxed);
    PollPlan plan;
    plan.wantRefresh = autoRefresh_ && !discovery_.isScanActive () && !isHeld;
    plan.wantSample = true;
    plan.wantFallbackScan = (!workers.isStarted () && discovery_.isScanActive () && !isHeld);

    struct TimerSlot
    {
      bool active;
      std::chrono::steady_clock::time_point deadline;
    };
    const int scanMs = io_.isBusy () ? 200 : 10;
    const TimerSlot slots[3] = {
      { plan.wantRefresh, nextAutoRefresh_ },
      { plan.wantSample, nextProcSample_ },
      { plan.wantFallbackScan, now + std::chrono::milliseconds (scanMs) }
    };
    int best = -1;
    for (const auto &s : slots)
      {
	if (!s.active)
	  {
	    continue;
	  }
	const auto diffNs = std::chrono::duration_cast<std::chrono::nanoseconds> (s.deadline - now).count ();
	const int ms = (diffNs <= 0) ? 0 : static_cast<int> ((diffNs + 999999) / 1000000);
	if (best < 0 || ms < best)
	  {
	    best = ms;
	  }
      }
    if (panelOn_ && ovLoading_ && (best < 0 || best > 25))
      {
	best = 25;
      }
    plan.timeoutMs = best;
    return plan;
  }

  bool
  InteractiveViewer::sampleMonitorsTick (WorkerPool &workers, std::chrono::steady_clock::time_point tNow)
  {
    const bool gate = isHoldGateActive ();
    const bool activeMode = gate || hold_.load (std::memory_order_relaxed) || discovery_.isScanActive () || autoRefresh_;
    nextProcSample_ = tNow + std::chrono::seconds (activeMode ? 1 : 3);
    const bool wasHold = hold_.load (std::memory_order_relaxed);
    const bool wasBusy = io_.isBusy ();
    const std::string prevSrv = proc_.serverStateName ();
    const std::string prevUtil = proc_.snapshot ().util;
    proc_.scan (opts_.dbName, vols_.vinfPath (), vols_.logInfo ().release, vols_.activeLogPath ());
    bool newHold = false;
    if (gate)
      {
	std::string hr;
	const bool h = proc_.holdReason (hr);
	if (!h)
	  {
	    holdOverride_ = false;
	  }
	newHold = h && !holdOverride_;
      }
    else
      {
	holdOverride_ = false;
	newHold = false;
      }
    if (io_.state () != 0)
      {
	io_.sample (proc_.snapshot ().serverPid);
      }
    hold_.store (newHold, std::memory_order_relaxed);
    if (wasHold && !newHold)
      {
	status2_ = loc ("the run beside the database ended - scan and refresh resumed",
	                "\xec\x98\x86\xec\x97\x90\xec\x84\x9c \xeb\x8f\x8c\xeb\x8d\x98 "
	                "\xec\x9e\x91\xec\x97\x85\xec\x9d\xb4 \xeb\x81\x9d\xeb\x82\xa8 - "
	                "\xec\x8a\xa4\xec\xba\x94\xc2\xb7\xec\x83\x88\xeb\xa1\x9c\xea\xb3"
	                "\xa0\xec\xb9\xa8 \xec\x9e\xac\xea\xb0\x9c");
	workers.wakeWorkerA ();
      }
    if (wasHold != newHold || wasBusy != io_.isBusy () || prevSrv != proc_.serverStateName ()
        || prevUtil != proc_.snapshot ().util)
      {
	forceFull_ = true;
	return true;
      }
    return false;
  }

  InteractiveViewer::TickAction
  InteractiveViewer::runFallbackScanTick (WorkerPool &workers, std::chrono::steady_clock::time_point tNow)
  {
    const bool idle = std::chrono::duration_cast<std::chrono::seconds> (tNow - lastKeyTime_).count () > 2;
    const bool busy = io_.isBusy ();
    try
      {
	(void)discovery_.stepProgressive (busy ? 128 : 1024, idle && !busy, false, busy);
      }
    catch (const std::bad_alloc &)
      {
	discovery_.abortScan ();
	autoRefresh_ = false;
	syncHoldGate (workers);
	status2_ = loc ("scan stopped (out of memory) - partial map shown",
	                "\xec\x8a\xa4\xec\xba\x94 \xec\xa4\x91\xeb\x8b\xa8 "
	                "(\xeb\xa9\x94\xeb\xaa\xa8\xeb\xa6\xac \xeb\xb6\x80\xec\xa1\xb1) - "
	                "\xeb\xb6\x80\xeb\xb6\x84 \xec\xa7\x80\xeb\x8f\x84 \xed\x91\x9c\xec\x8b\x9c");
	lastWorkerPaint_ = tNow;
	forceFull_ = true;
	return TickAction::Repaint;
      }
    if (!discovery_.isScanActive ())
      {
	refreshGen_.fetch_add (1, std::memory_order_relaxed);
	if (pendingTempRescan_)
	  {
	    bool volsEmpty = false;
	    if (tryPendingTempRescan (workers, volsEmpty))
	      {
		if (volsEmpty)
		  {
		    return TickAction::Quit;
		  }
		forceFull_ = true;
		lastWorkerPaint_ = tNow;
		return TickAction::Repaint;
	      }
	  }
      }
    const auto sincePaint = std::chrono::duration_cast<std::chrono::milliseconds> (tNow - lastWorkerPaint_).count ();
    if (!discovery_.isScanActive () || sincePaint >= 150)
      {
	lastWorkerPaint_ = tNow;
	forceFull_ = true;
	return TickAction::Repaint;
      }
    return TickAction::Continue;
  }

  InteractiveViewer::TickAction
  InteractiveViewer::runAutoRefreshTick (Volume &vol, WorkerPool &workers, std::chrono::steady_clock::time_point tNow,
                                         bool &repaintOut)
  {
    (void)vol;
    nextAutoRefresh_ = tNow + std::chrono::seconds (opts_.tickSec);
    if (io_.isBusy ())
      {
	return TickAction::Continue;
      }
    if (bufmap_.isEnabled () && bufmap_.reloadIfChanged (vols_))
      {
	forceFull_ = true;
	repaintOut = true;
      }
    pendingTempRescan_ = true;
    if (workers.isStarted ())
      {
	workers.requestRefresh (opts_.residency ? vi_ : -1);
	return TickAction::Continue;
      }
    {
      bool volsEmpty = false;
      if (tryPendingTempRescan (workers, volsEmpty) && volsEmpty)
	{
	  return TickAction::Quit;
	}
    }
    Volume &curVol = vols_.at (vi_);
    bool ok = false;
    bool ioErr = false;
    try
      {
	ok = discovery_.refresh (&ioErr);
      }
    catch (const std::bad_alloc &)
      {
	ok = false;
      }
    if (ok)
      {
	refreshGen_.fetch_add (1, std::memory_order_relaxed);
	INT16 failVol = -1;
	int failErrno = 0;
	if (ioErr && discovery_.lastRefreshIoFail (failVol, failErrno))
	  {
	    char eb[192];
	    std::snprintf (eb, sizeof (eb), "refreshed with vol %d I/O error (%s)", static_cast<int> (failVol),
	                   std::strerror (failErrno));
	    status2_ = eb;
	  }
	else if (permInodeChanged_)
	  {
	    status2_ = loc ("permanent volume file replaced on disk (restart viewer)",
	                    "\xec\x98\x81\xea\xb5\xac \xeb\xb3\xbc\xeb\xa5\xa8 inode \xeb\xb3\x80\xea\xb2\xbd\xeb\x90\xa8 (\xeb\xb7\xb0\xec\x96\xb4 \xec\x9e\xac\xec\x8b\x9c\xec\x9e\x91 \xed\x95\x84\xec\x9a\x94)");
	  }
	if (opts_.residency)
	  {
	    (void)curVol.readResidency ();
	    residRequestedVi_ = vi_;
	    residRequestedNSect_ = curVol.nSectTotal ();
	  }
      }
    else if (ioErr)
      {
	INT16 failVol = -1;
	int failErrno = 0;
	if (discovery_.lastRefreshIoFail (failVol, failErrno))
	  {
	    char eb[192];
	    std::snprintf (eb, sizeof (eb), "refresh skipped: vol %d stab read failed (%s)", static_cast<int> (failVol),
	                   std::strerror (failErrno));
	    status2_ = eb;
	  }
	else
	  {
	    status2_ = loc ("refresh skipped (sector table read failed)",
	                    "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 "
	                    "\xea\xb1\xb4\xeb\x84\x88\xeb\x9c\x80 (\xec\x84\xb9\xed\x84\xb0 "
	                    "\xed\x85\x8c\xec\x9d\xb4\xeb\xb8\x94 \xec\x9d\xbd\xea\xb8\xb0 "
	                    "\xec\x8b\xa4\xed\x8c\xa8)");
	  }
      }
    else
      {
	autoRefresh_ = false;
	syncHoldGate (workers);
	status2_ = loc ("refresh failed (out of memory) - auto-refresh paused",
	                "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 "
	                "\xec\x8b\xa4\xed\x8c\xa8 (\xeb\xa9\x94\xeb\xaa\xa8\xeb\xa6\xac "
	                "\xeb\xb6\x80\xec\xa1\xb1) - \xec\x9e\x90\xeb\x8f\x99 "
	                "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 \xec\xa4\x91\xec\xa7\x80");
      }
    forceFull_ = true;
    return TickAction::Repaint;
  }

  InteractiveViewer::TickAction
  InteractiveViewer::handleTimeoutTick (Volume &vol, WorkerPool &workers, const PollPlan &plan)
  {
    const auto tNow = std::chrono::steady_clock::now ();
    bool repaint = false;
    if (plan.wantSample && tNow >= nextProcSample_)
      {
	repaint = sampleMonitorsTick (workers, tNow);
      }
    if (plan.wantFallbackScan && !hold_.load (std::memory_order_relaxed))
      {
	return runFallbackScanTick (workers, tNow);
      }
    if (plan.wantRefresh && !hold_.load (std::memory_order_relaxed) && tNow >= nextAutoRefresh_)
      {
	const TickAction ra = runAutoRefreshTick (vol, workers, tNow, repaint);
	if (ra != TickAction::Continue)
	  {
	    return ra;
	  }
      }
    return repaint ? TickAction::Repaint : TickAction::Continue;
  }

  void
  InteractiveViewer::applyWorkerNotice (WorkerPool &workers, WorkerNotice notice)
  {
    switch (notice)
      {
      case WorkerNotice::RefreshFailed:
	autoRefresh_ = false;
	syncHoldGate (workers);
	status2_ = loc ("refresh failed (out of memory) - auto-refresh paused",
	                "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 \xec\x8b\xa4\xed\x8c\xa8 "
	                "(\xeb\xa9\x94\xeb\xaa\xa8\xeb\xa6\xac \xeb\xb6\x80\xec\xa1\xb1) - "
	                "\xec\x9e\x90\xeb\x8f\x99 \xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 "
	                "\xec\xa4\x91\xec\xa7\x80");
	break;
      case WorkerNotice::RefreshIoFailed:
	{
	  INT16 failVol = -1;
	  int failErrno = 0;
	  if (discovery_.lastRefreshIoFail (failVol, failErrno))
	    {
	      char eb[192];
	      std::snprintf (eb, sizeof (eb), "refresh skipped: vol %d stab read failed (%s)",
	                     static_cast<int> (failVol), std::strerror (failErrno));
	      status2_ = eb;
	    }
	  else
	    {
	      status2_ = loc ("refresh skipped (sector table read failed)",
	                      "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 "
	                      "\xea\xb1\xb4\xeb\x84\x88\xeb\x9c\x80 (\xec\x84\xb9\xed\x84\xb0 "
	                      "\xed\x85\x8c\xec\x9d\xb4\xeb\xb8\x94 \xec\x9d\xbd\xea\xb8\xb0 "
	                      "\xec\x8b\xa4\xed\x8c\xa8)");
	    }
	}
	break;
      case WorkerNotice::ScanFailed:
	autoRefresh_ = false;
	syncHoldGate (workers);
	status2_ = loc ("scan stopped (out of memory) - partial map shown",
	                "\xec\x8a\xa4\xec\xba\x94 \xec\xa4\x91\xeb\x8b\xa8 "
	                "(\xeb\xa9\x94\xeb\xaa\xa8\xeb\xa6\xac \xeb\xb6\x80\xec\xa1\xb1) - "
	                "\xeb\xb6\x80\xeb\xb6\x84 \xec\xa7\x80\xeb\x8f\x84 \xed\x91\x9c\xec\x8b\x9c");
	break;
      case WorkerNotice::RefreshDone:
	{
	  INT16 failVol = -1;
	  int failErrno = 0;
	  if (discovery_.lastRefreshIoFail (failVol, failErrno))
	    {
	      char eb[192];
	      std::snprintf (eb, sizeof (eb), "refreshed with vol %d I/O error (%s)", static_cast<int> (failVol),
	                     std::strerror (failErrno));
	      status2_ = eb;
	    }
	  else if (permInodeChanged_)
	  {
	    status2_ = loc ("permanent volume file replaced on disk (restart viewer)",
	                    "\xec\x98\x81\xea\xb5\xac \xeb\xb3\xbc\xeb\xa5\xa8 inode \xeb\xb3\x80\xea\xb2\xbd\xeb\x90\xa8 (\xeb\xb7\xb0\xec\x96\xb4 \xec\x9e\xac\xec\x8b\x9c\xec\x9e\x91 \xed\x95\x84\xec\x9a\x94)");
	  }
	  else
	    {
	      status2_ = loc ("refreshed (incremental)",
	                      "\xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8 "
	                      "\xec\x99\x84\xeb\xa3\x8c (\xec\xa6\x9d\xeb\xb6\x84)");
	    }
	}
	break;
      case WorkerNotice::None:
	break;
      }
  }

  InteractiveViewer::WakeupAction
  InteractiveViewer::handleWorkerWakeup (WorkerPool &workers, bool stdinReady)
  {
    workers.drainWakeups ();
    const WorkerNotice notice = workers.consumeNotice ();
    bool listChanged = false;
    if (pendingTempRescan_
        && (notice == WorkerNotice::RefreshDone || notice == WorkerNotice::RefreshFailed
            || notice == WorkerNotice::RefreshIoFailed || !discovery_.isScanActive ()))
      {
	bool volsEmpty = false;
	listChanged = tryPendingTempRescan (workers, volsEmpty);
	if (volsEmpty)
	  {
	    return WakeupAction::QuitNow;
	  }
	if (listChanged)
	  {
	    workers.requestRefresh (opts_.residency ? vi_ : -1);
	  }
      }
    applyWorkerNotice (workers, notice);
    if (listChanged)
      {
	forceFull_ = true;
	return WakeupAction::RepaintNow;
      }
    const auto now2 = std::chrono::steady_clock::now ();
    const auto sinceMs = std::chrono::duration_cast<std::chrono::milliseconds> (now2 - lastWorkerPaint_).count ();
    const bool suppressThrottle = hold_.load (std::memory_order_relaxed) || panelOn_;
    if (!stdinReady && notice == WorkerNotice::None && discovery_.isScanActive () && !suppressThrottle
        && sinceMs < 150)
      {
	return WakeupAction::LoopSelect;
      }
    lastWorkerPaint_ = now2;
    forceFull_ = true;
    return stdinReady ? WakeupAction::ReadStdin : WakeupAction::RepaintNow;
  }

  InteractiveViewer::KeyReadResult
  InteractiveViewer::readKeyByte (const TerminalGuard &term, unsigned char &chOut)
  {
    unsigned char ch = 0;
    ssize_t rr = 0;
    do
      {
	rr = read (0, &ch, 1);
      }
    while (rr < 0 && errno == EINTR && !TerminalGuard::isResized ());
    if (rr < 0 && errno == EINTR)
      {
	return KeyReadResult::Ignore;
      }
    if (rr <= 0)
      {
	return KeyReadResult::Eof;
      }
    if ((ch & 0xF0) == 0xE0)
      {
	unsigned char k2 = 0, k3 = 0;
	struct termios t3 = term.rawMode ();
	t3.c_cc[VMIN] = 0;
	t3.c_cc[VTIME] = 1;
	tcsetattr (0, TCSANOW, &t3);
	auto readByteRetry = [] (unsigned char &dst) -> bool {
	  ssize_t r2 = 0;
	  do
	    {
	      r2 = read (0, &dst, 1);
	    }
	  while (r2 < 0 && errno == EINTR);
	  return r2 == 1;
	};
	const bool got2 = (readByteRetry (k2) && readByteRetry (k3));
	tcsetattr (0, TCSANOW, &term.rawMode ());
	if (!got2)
	  {
	    return KeyReadResult::Ignore;
	  }
	const unsigned int cp
	    = ((static_cast<unsigned int> (ch & 0x0F)) << 12) | ((static_cast<unsigned int> (k2 & 0x3F)) << 6)
	    | (k3 & 0x3F);
	const std::string keys = HangulMapper::toKeys (cp);
	if (keys.empty ())
	  {
	    return KeyReadResult::Ignore;
	  }
	ch = static_cast<unsigned char> (keys[0]);
	if (keys.size () > 1)
	  {
	    pendingKeys_ = keys.substr (1);
	  }
      }
    chOut = (ch == '\r' || ch == '\n') ? static_cast<unsigned char> (' ') : ch;
    return KeyReadResult::GotKey;
  }

  int
  InteractiveViewer::pollInputFds (WorkerPool &workers, const PollPlan &plan, bool &stdinReadyOut, bool &pipeReadyOut)
  {
    struct pollfd pfds[2]{};
    pfds[0].fd = 0;
    pfds[0].events = POLLIN;
    nfds_t nfds = 1;
    if (workers.isStarted ())
      {
	pfds[1].fd = workers.wakeupReadFd ();
	pfds[1].events = POLLIN;
	nfds = 2;
      }
    workers.endUiRead ();
    const int rv = ::poll (pfds, nfds, plan.timeoutMs);
    workers.beginUiRead ();
    stdinReadyOut = (rv > 0) && ((pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0);
    pipeReadyOut = (rv > 0) && (nfds == 2) && ((pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0);
    return rv;
  }

  bool
  InteractiveViewer::waitAndDispatchInput (Volume &vol, WorkerPool &workers, const TerminalGuard &term, int scrCols,
                                           int scrRows, long ovPg)
  {
    (void)scrCols;
    (void)scrRows;
    for (;;)
      {
	if (TerminalGuard::consumeResized ())
	  {
	    forceFull_ = true;
	    return true;
	  }
	discovery_.setPreferredVolume (vi_);
	if (!pendingKeys_.empty ())
	  {
	    const unsigned char ch = static_cast<unsigned char> (pendingKeys_[0]);
	    pendingKeys_.erase (0, 1);
	    return dispatchKey (ch, vol, workers, term, ovPg);
	  }

	bool stdinReady = false;
	bool pipeReady = false;
	const PollPlan plan = computePollPlan (workers);
	const int rv = pollInputFds (workers, plan, stdinReady, pipeReady);
	if (rv < 0)
	  {
	    if (errno != EINTR)
	      {
		return false;
	      }
	    if (TerminalGuard::consumeResized ())
	      {
		forceFull_ = true;
		return true;
	      }
	    continue;
	  }
	if (rv == 0)
	  {
	    const TickAction ta = handleTimeoutTick (vol, workers, plan);
	    if (ta != TickAction::Continue)
	      {
		return ta == TickAction::Repaint;
	      }
	    continue;
	  }
	bool pipeRepaintPending = false;
	if (plan.wantSample && std::chrono::steady_clock::now () >= nextProcSample_)
	  {
	    if (sampleMonitorsTick (workers, std::chrono::steady_clock::now ()))
	      {
		pipeRepaintPending = true;
	      }
	  }
	if (pipeReady)
	  {
	    const WakeupAction wa = handleWorkerWakeup (workers, stdinReady);
	    if (wa == WakeupAction::LoopSelect)
	      {
		continue;
	      }
	    if (wa != WakeupAction::ReadStdin)
	      {
		return wa == WakeupAction::RepaintNow;
	      }
	    pipeRepaintPending = true;
	  }

	unsigned char ch = 0;
	const KeyReadResult kr = readKeyByte (term, ch);
	if (kr != KeyReadResult::GotKey)
	  {
	    if (kr == KeyReadResult::Eof)
	      {
		return false;
	      }
	    if (pipeRepaintPending || TerminalGuard::consumeResized ())
	      {
		forceFull_ = true;
		return true;
	      }
	    continue;
	  }
	lastKeyTime_ = std::chrono::steady_clock::now ();
	workers.noteKeypress ();
	const bool keep = dispatchKey (ch, vol, workers, term, ovPg);
	if (!keep)
	  {
	    return false;
	  }
	if (skipRedrawOnce_)
	  {
	    skipRedrawOnce_ = false;
	    continue;
	  }
	return true;
      }
  }

  bool
  InteractiveViewer::run ()
  {
    TerminalGuard term;
    if (!term.enter ())
      {
	return false;
      }

    if (opts_.volFilter.isEnabled ())
      {
	for (int vskip = 0; vskip < vols_.count (); vskip++)
	  {
	    if (opts_.volFilter.isSelected (vols_.at (vskip).volId ()))
	      {
		vi_ = vskip;
		break;
	      }
	  }
      }

    {
      std::string hr;
      hold_.store (isHoldGateActive () && proc_.holdReason (hr), std::memory_order_relaxed);
    }

    const auto startNow = std::chrono::steady_clock::now ();
    nextProcSample_ = startNow + std::chrono::seconds (1);
    nextAutoRefresh_ = startNow + std::chrono::seconds (opts_.tickSec);
    lastKeyTime_ = startNow;

    WorkerPool workers (vols_, discovery_, io_, hold_, refreshGen_, opts_.ioLimitMbS);
    (void)workers.start ();

    for (;;)
      {
	workers.beginUiRead ();
	if (vols_.count () <= 0)
	  {
	    workers.endUiRead ();
	    break;
	  }
	if (vi_ >= vols_.count ())
	  {
	    vi_ = vols_.count () - 1;
	  }
	const unsigned rgen = refreshGen_.load (std::memory_order_acquire);
	if (bufmap_.isLoaded () && rgen != lastBufmapRefreshGen_)
	  {
	    (void)bufmap_.syncWithVolumes (vols_);
	    lastBufmapRefreshGen_ = rgen;
	  }
	Volume &vol = vols_.at (vi_);
	const unsigned diagSgen = discovery_.scanSliceGen ();
	const bool diagScan = discovery_.isScanActive ();
	if (rgen != lastDiagRefreshGen_ || diagSgen != lastDiagSliceGen_ || vols_.count () != lastDiagVolCount_
	    || diagScan != lastDiagScanActive_)
	  {
	    refreshLiveDiagnostics ();
	  }

	int scrCols = 80, scrRows = 24;
	TerminalGuard::getWindowSize (scrCols, scrRows);

	bool full = false;
	computeFrameGeometry (vol, workers, scrCols, scrRows, full);

	long ovPg = -1, ovSdel = 0, ovSdead = 0;
	updateDrilldownPanels (vol, workers, ovPg, ovSdel, ovSdead);
	if (forceFull_)
	  {
	    full = true;
	  }

	std::fputs ("\033[?2026h", stdout);

	if (!full)
	  {
	    const int oc = prevCy_ * mapw_ + prevCx_;
	    const int nc = curY_ * mapw_ + curX_;
	    cellPrinter_.reset ();
	    std::printf ("\033[%d;%dH", 5 + prevCy_, prevCx_ + 3);
	    cellPrinter_.putCell (cellRender_[static_cast<size_t> (oc)].data (), false, cursorBorder_);
	    std::printf ("\033[%d;%dH", 5 + curY_, curX_ + 3);
	    cellPrinter_.putCell (cellRender_[static_cast<size_t> (nc)].data (), true, cursorBorder_);
	  }
	else
	  {
	    const auto &r = vol.read ();
	    long res = 0, switches = 0;
	    int64_t alloc = 0;
	    for (DKNSECTS sct = 0; sct < vol.nSectTotal (); sct++)
	      {
		const size_t sid = static_cast<size_t> (sct);
		res += r.stab[sid];
		alloc += r.alloc[sid];
		if (sct > 0 && r.owner[sid] >= 0 && r.owner[sid - 1] >= 0 && r.owner[sid] != r.owner[sid - 1])
		  {
		    switches++;
		  }
	      }
	    drawTopBar (vol, scrCols, res, alloc, switches);
	    drawMapGrid (vol);
	    drawBottomBorder (vol);
	  }

	if (panelOn_)
	  {
	    const OverlayGeometry prevGeom = prevOvGeom_;
	    const int prevW = prevOvW_;
	    buildOverlayInfo (vol, ovPg, ovSdel, ovSdead);
	    DrilldownOverlay::DrawParams dp{ vol,
	                                     sectPanel_,
	                                     pagePanel_,
	                                     inspector_,
	                                     bufmap_,
	                                     opts_.residency,
	                                     opts_.deep,
	                                     asciiFrame_,
	                                     (ovPg >= 0) ? (ovPg / kSectNPages) : -1,
	                                     ovPg,
	                                     ovSlot_,
	                                     ovFocus_,
	                                     scrCols,
	                                     scrRows,
	                                     ovSdel,
	                                     ovSdead,
	                                     ovHeap_,
	                                     curX_ >= mapw_ / 2,
	                                     mapw_ + 4,
	                                     static_cast<long> (curY_ * mapw_ + curX_) * perPages_,
	                                     perPages_,
	                                     maph_,
	                                     sectGrid_,
	                                     pageGrid_,
	                                     ovLoading_,
	                                     ovPageBufValid_ ? ovPageBuf_.data () : nullptr,
	                                     ovPageBufValid_ };
	    drilldown_.draw (dp);
	    if (!full)
	      {
		restoreExposedOverlayRows (vol, prevGeom, prevW, drilldown_.geometry ());
	      }
	    prevOvGeom_ = drilldown_.geometry ();
	    prevOvW_ = ovWCur_ + 4;
	  }
	else
	  {
	    prevOvGeom_ = OverlayGeometry{};
	    prevOvW_ = 0;
	  }
	if (fileViewOn_)
	  {
	    fileList_.draw (files_, inspector_, fvSel_, scrCols, scrRows, fvW_, mapw_ + 4, curX_ >= mapw_ / 2, maph_,
	                    asciiFrame_);
	  }

	if (!panelOn_ || ovFocus_ == 0)
	  {
	    const int mcc = curY_ * mapw_ + curX_;
	    ovLive_.clear ();
	    if (mcc >= 0 && static_cast<size_t> (mcc) < cellState_.size ()
	        && cellState_[static_cast<size_t> (mcc)] != ' ')
	      {
		const int scanPct = (discovery_.scanTotal () > 0)
		    ? static_cast<int> (100 * discovery_.scanProbed () / discovery_.scanTotal ())
		    : 0;
		ovLive_ = inspector_.describeCell (
		    vol, perPages_, cellState_[static_cast<size_t> (mcc)], cellOwner_[static_cast<size_t> (mcc)],
		    cellP0_[static_cast<size_t> (mcc)], cellAlloc_[static_cast<size_t> (mcc)], bufmap_, langKo_,
		    scanPct, refreshGen_.load (std::memory_order_relaxed), asciiFrame_,
		    discovery_.trackerState (), discovery_.sweepLeft ());
	      }
	  }
	if (fileViewOn_ && !fileList_.empty ())
	  {
	    const auto &fr = fileList_.row (fvSel_);
	    FileEntry &ff = files_[fr.fileIdx];
	    const int fk = FileTypeInfo::kindIndex (ff.ftype);
	    const std::string fn
		= OID_ISNULL (&ff.classOid) ? FileTypeInfo::fileTypeName (ff.ftype) : inspector_.resolveClassName (ff);
	    char buf[512];
	    const int frole = FileTypeInfo::objectRole (ff.ftype);
	    const char *ftag = (ff.ftype == FILE_OOS) ? ansi::tagOos (asciiFrame_)
		: (frole == 2)                        ? ansi::tagOvf (asciiFrame_)
		: (fk == 0)                           ? ansi::kTagH
		: (fk == 1)                           ? ansi::kTagI
						      : "";
	    std::snprintf (buf, sizeof (buf),
	                   "%s%s\x01 VFID %d|%d | %s | sectors %d (first %ld) | pages "
	                   "%d (%d user, %d free)",
	                   ftag, fn.c_str (), static_cast<int> (ff.vfid.volid), static_cast<int> (ff.vfid.fileid),
	                   FileTypeInfo::fileTypeName (ff.ftype), fr.sectCount, fr.firstSect, ff.nPageTotal,
	                   ff.nPageUser, ff.nPageFree);
	    ovLive_ = buf;
	  }

	std::string bar;
	if (!ovLive_.empty () && !status2_.empty () && !panelOn_)
	  {
	    std::string live = ovLive_;
	    for (char &ch : live)
	      {
		if (ch == '\x01')
		  {
		    ch = ' ';
		  }
	      }
	    bar = live + "\x01" + status2_;
	  }
	else if (!ovLive_.empty ())
	  {
	    bar = ovLive_;
	  }
	else
	  {
	    bar = status2_;
	  }
	drawStatusBar (bar, scrCols, scrRows);

	std::printf ("\033[?25l\033[%d;%dH\033[?2026l", scrRows, scrCols);
	std::fflush (stdout);
	tcdrain (fileno (stdout));

	prevVi_ = vi_;
	prevCols_ = scrCols;
	prevRows_ = scrRows;
	prevCx_ = curX_;
	prevCy_ = curY_;
	forceFull_ = false;
	workers.noteUiFrameCompleted ();

	if (!waitAndDispatchInput (vol, workers, term, scrCols, scrRows, ovPg))
	  {
	    workers.endUiRead ();
	    break;
	  }
	workers.endUiRead ();
      }

    workers.stop ();
    return true;
  }
} // namespace cub_volmap
