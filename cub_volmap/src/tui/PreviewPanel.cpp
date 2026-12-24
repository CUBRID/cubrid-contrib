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

#include "tui/PreviewPanel.hpp"
#include "core/FormatUtil.hpp"
#include "tui/GridWindow.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace cub_volmap
{
  void
  PreviewPanel::ensure (int rows, int w)
  {
    if (rows_ == rows && w_ == w)
      {
	return;
      }
    rows_ = rows;
    w_ = w;
    const size_t n = static_cast<size_t> (std::max (0, rows * w));
    color_.assign (n, 0);
    glyph_.assign (n, ' ');
    aux_.assign (n, 0);
    rbg_.assign (n, 0);
    invalidateCache ();
    hlCell = -1;
    nfoot_ = 0;
    isOvfPage = false;
    isOosPage = false;
    ovfChunkIndex = -1;
    bytesPerCell = 0;
    footVal[0] = 0;
    footVal[1] = 0;
    pageKind = PageViewKind::Empty;
    pagePtype = 0;
    mismatchVolId = -1;
    mismatchPageId = -1;
  }

  void
  PreviewPanel::clear ()
  {
    std::fill (glyph_.begin (), glyph_.end (), ' ');
    std::fill (color_.begin (), color_.end (), 0);
    std::fill (aux_.begin (), aux_.end (), 0);
    std::fill (rbg_.begin (), rbg_.end (), 0);
    invalidateCache ();
    hlCell = -1;
    nfoot_ = 0;
    isOvfPage = false;
    isOosPage = false;
    ovfChunkIndex = -1;
    bytesPerCell = 0;
    footVal[0] = 0;
    footVal[1] = 0;
    pageKind = PageViewKind::Empty;
    pagePtype = 0;
    mismatchVolId = -1;
    mismatchPageId = -1;
  }

  void
  PreviewPanel::invalidateCache () noexcept
  {
    cachedKey_ = -1;
    cachedVolId_ = -1;
    cachedVolInst_ = 0;
    cachedHl_ = -1;
    cachedLevel_ = -1;
    cachedBase_ = -1;
    cachedTone_ = -1;
    cachedResGen_ = 0;
    pageCacheGen_ = {};
    sectCacheGen_ = {};
  }

  void
  PreviewPanel::fillOnePage (const Volume &vol, const FileRegistry &files, const RecordInspector &inspector,
                             bool residencyOn, bool deepOn, bool scanActive, long sect, long pg, int cell,
                             const char *page, bool readable, int tone, long &sectDel, long &sectDead)
  {
    const size_t ci = static_cast<size_t> (cell);
    const int i = static_cast<int> (pg % kSectNPages);

    if (residencyOn && vol.residency ().available ())
      {
	const int sub = vol.ioPageSize () / 4096;
	const double rr
	    = (sub > 0) ? (static_cast<double> (vol.residency ().pageRes (static_cast<size_t> (pg))) / sub) : 0.0;
	rbg_[ci] = static_cast<char> ((rr >= 0.8) ? 2 : (rr >= 0.3) ? 1 : 0);
      }

    const auto &r = vol.read ();
    if (sect >= vol.nSectTotal () || !r.stab[static_cast<size_t> (sect)])
      {
	glyph_[ci] = '.';
	return;
      }
    if (((r.pagebm[static_cast<size_t> (sect)] >> i) & 1) == 0)
      {
	const bool unownedNonSys = (r.owner[static_cast<size_t> (sect)] < 0 && !scanActive
	                            && !vol.isSystemSector (static_cast<DKNSECTS> (sect)));
	glyph_[ci] = (unownedNonSys || (vol.stabOutOfRange () && r.owner[static_cast<size_t> (sect)] < 0)) ? '?' : '_';
	return;
      }
    if (!readable || page == nullptr)
      {
	glyph_[ci] = '?';
	return;
      }
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (page);
    if (pr->pageid != static_cast<PAGEID> (pg) || pr->volid != vol.volId ())
      {
	glyph_[ci] = '?';
	return;
      }
    if ((pr->pflag & 0x3) != 0)
      {
	glyph_[ci] = 'E';
	return;
      }
    if (deepOn && pr->ptype == PAGE_HEAP)
      {
	inspector.countPageDeadStats (vol, page, sectDel, sectDead);
      }
    if (pr->ptype == PAGE_FTAB || pg <= static_cast<long> (vol.sysLastPage ()))
      {
	glyph_[ci] = '#';
	return;
      }

    glyph_[ci] = 'b';
    if (pr->ptype == PAGE_OVERFLOW)
      {
	const OvfPageInfo ovf = inspector.inspectOvfPage (vol, pg, page, false);
	const double fill = ovf.lengthKnown
	    ? (static_cast<double> (ovf.hdrBytes + ovf.usedBytes) / static_cast<double> (vol.userSize ()))
	    : ((ovf.nextPageId >= 0) ? 1.0 : 0.5);
	aux_[ci] = static_cast<char> ((fill >= 0.9)       ? 0
	                                  : (fill >= 0.7) ? 1
	                                  : (fill >= 0.5) ? 2
	                                  : (fill >= 0.3) ? 3
	                                                  : 4);
      }
    else if (isSlottedDataPage (pr->ptype))
      {
	const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (page + userAreaOffset ());
	const double fill = (sp->total_free >= 0 && sp->total_free <= vol.userSize ())
	    ? (1.0 - static_cast<double> (sp->total_free) / static_cast<double> (vol.userSize ()))
	    : 1.0;
	aux_[ci] = static_cast<char> ((fill >= 0.9)       ? 0
	                                  : (fill >= 0.7) ? 1
	                                  : (fill >= 0.5) ? 2
	                                  : (fill >= 0.3) ? 3
	                                                  : 4);
      }
    else
      {
	aux_[ci] = 0;
      }

    const int ow = r.owner[static_cast<size_t> (sect)];
    if (ow < 0 || ow >= files.count ())
      {
	color_[ci] = 5;
      }
    else if (FileTypeInfo::objectRole (files[ow].ftype) == 2)
      {
	color_[ci] = tone ? kColorOosDark : kColorOosLight;
      }
    else if (FileTypeInfo::kindIndex (files[ow].ftype) == 4)
      {
	color_[ci] = static_cast<char> (20 + (ow % 6));
      }
    else
      {
	color_[ci] = static_cast<char> (FileTypeInfo::kindIndex (files[ow].ftype) + (tone ? 30 : 0));
      }
  }

  int
  PreviewPanel::fillSectorSpan (Volume &vol, const FileRegistry &files, const RecordInspector &inspector,
                                bool residencyOn, bool deepOn, bool scanActive, long basePage, long pselPg, int tone0,
                                long &sdel, long &sdead, int &pselCellOut, int &pselToneOut, PanelGen gen)
  {
    const bool resAvail = residencyOn && vol.residency ().available ();
    const unsigned resGen = vol.residencyGen ();
    const uint64_t volInst = vol.instanceId ();
    if (cachedLevel_ == 2 && cachedVolId_ == vol.volId () && cachedVolInst_ == volInst && cachedBase_ == basePage
        && cachedTone_ == tone0 && sectCacheSelLo_ == selLo && sectCacheSelHi_ == selHi
        && sectCacheResOn_ == residencyOn && sectCacheResAvail_ == resAvail && cachedResGen_ == resGen
        && sectCacheDeep_ == deepOn && sectCacheScanActive_ == scanActive && sectCacheGen_ == gen)
      {
	sdel = sectCacheSdel_;
	sdead = sectCacheSdead_;
	pselCellOut = -1;
	pselToneOut = tone0;
	if (pselPg >= basePage && pselPg < basePage + sectCacheCount_)
	  {
	    pselCellOut = static_cast<int> (pselPg - basePage);
	    if (pselCellOut >= 0 && static_cast<size_t> (pselCellOut) < sectCellTones_.size ())
	      {
		pselToneOut = sectCellTones_[static_cast<size_t> (pselCellOut)];
	      }
	  }
	return sectCacheCount_;
      }

    const int slots = w_ * rows_;
    pselCellOut = -1;
    pselToneOut = tone0;
    std::fill (glyph_.begin (), glyph_.end (), ' ');
    std::fill (color_.begin (), color_.end (), 0);
    std::fill (aux_.begin (), aux_.end (), 0);
    std::fill (rbg_.begin (), rbg_.end (), 0);
    sectCellTones_.assign (static_cast<size_t> (std::max (0, slots)), tone0);

    const size_t sectBytes = static_cast<size_t> (kSectNPages) * static_cast<size_t> (vol.ioPageSize ());
    std::vector<char> sectbuf (sectBytes);
    long curSect = -1;
    ssize_t got = 0;
    int prevOwner = -2;
    int tone = tone0;

    int cell = 0;
    for (; cell < slots; cell++)
      {
	const long pg = basePage + cell;
	if (pg < 0 || pg >= vol.totalPages ())
	  {
	    break;
	  }
	const long sect = pg / kSectNPages;
	const int i = static_cast<int> (pg % kSectNPages);
	if (sect != curSect)
	  {
	    got = 0;
	    if (sect < vol.nSectTotal () && vol.read ().stab[static_cast<size_t> (sect)])
	      {
		got = vol.readRaw (sectbuf.data (), sectBytes,
		                   static_cast<off_t> (sect) * static_cast<off_t> (sectBytes));
	      }
	    curSect = sect;
	  }
	const int owner = (sect < vol.nSectTotal ()) ? vol.read ().owner[static_cast<size_t> (sect)] : -1;
	if (owner >= 0)
	  {
	    if (prevOwner >= 0 && owner != prevOwner)
	      {
		tone ^= 1;
	      }
	    prevOwner = owner;
	  }
	sectCellTones_[static_cast<size_t> (cell)] = tone;

	const char *page = nullptr;
	bool readable = false;
	if (static_cast<ssize_t> (static_cast<size_t> (i + 1) * static_cast<size_t> (vol.ioPageSize ())) <= got)
	  {
	    page = sectbuf.data () + static_cast<size_t> (i) * static_cast<size_t> (vol.ioPageSize ());
	    readable = true;
	  }
	if (pg == pselPg)
	  {
	    pselCellOut = cell;
	    pselToneOut = tone;
	  }
	fillOnePage (vol, files, inspector, residencyOn, deepOn, scanActive, sect, pg, cell, page, readable, tone, sdel,
	             sdead);
	if (selHi > selLo && (pg < selLo || pg > selHi))
	  {
	    color_[static_cast<size_t> (cell)] = kColorDim;
	  }
      }
    cachedLevel_ = 2;
    cachedVolId_ = vol.volId ();
    cachedVolInst_ = volInst;
    cachedBase_ = basePage;
    cachedTone_ = tone0;
    sectCacheSelLo_ = selLo;
    sectCacheSelHi_ = selHi;
    sectCacheResOn_ = residencyOn;
    sectCacheResAvail_ = resAvail;
    cachedResGen_ = resGen;
    sectCacheDeep_ = deepOn;
    sectCacheScanActive_ = scanActive;
    sectCacheGen_ = gen;
    sectCacheCount_ = cell;
    sectCacheSdel_ = sdel;
    sectCacheSdead_ = sdead;
    return cell;
  }

  bool
  PreviewPanel::buildPageByteGrid (const Volume &vol, const FileRegistry &files, const RecordInspector &inspector,
                                   bool residencyOn, const char *iopage, long pg, int hlSlot, int row0, int grows,
                                   int pageScrollBase, int pageTone, long &del, long &dead, int &perOut)
  {
    if (grows <= 0)
      {
	return false;
      }

    const int ncells = w_ * grows;
    if (!residencyOn || !vol.residency ().available () || pg < 0)
      {
	std::fill (rbg_.begin () + row0 * w_, rbg_.begin () + (row0 + grows) * w_, 0);
      }
    else
      {
	const int sub = vol.ioPageSize () / 4096;
	const double rr
	    = (sub > 0) ? (static_cast<double> (vol.residency ().pageRes (static_cast<size_t> (pg))) / sub) : 0.0;
	const char shade = static_cast<char> ((rr >= 0.8) ? 2 : (rr >= 0.3) ? 1 : 0);
	const int ncellReal = (vol.userSize () + kPageCellBytes - 1) / kPageCellBytes;
	int lim = std::min ({ row0 * w_ + ncellReal, (row0 + grows) * w_, w_ * rows_ });
	for (int c = row0 * w_; c < lim; c++)
	  {
	    rbg_[static_cast<size_t> (c)] = shade;
	  }
      }

    {
      const long psec = pg / kSectNPages;
      const int ow = (pg >= 0 && psec < vol.nSectTotal ()) ? vol.read ().owner[static_cast<size_t> (psec)] : -1;
      recFg = CellRenderer::fileFgColor (files, ow, pageTone);
    }

    const int prv = userAreaOffset ();
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage);
    pagePtype = static_cast<int> (pr->ptype);
    if (pr->pageid != static_cast<PAGEID> (pg) || pr->volid != vol.volId ())
      {
	pageKind = PageViewKind::HeaderMismatch;
	mismatchVolId = static_cast<int> (pr->volid);
	mismatchPageId = static_cast<long> (pr->pageid);
	return false;
      }
    if ((pr->pflag & 0x3) != 0)
      {
	pageKind = PageViewKind::Encrypted;
	return false;
      }

    isOvfPage = (pr->ptype == PAGE_OVERFLOW);
    isOosPage = isPageOos (pr->ptype);

    std::vector<unsigned char> bmap;
    int ovfHdrVis = 0;
    if (isOvfPage)
      {
	pageKind = PageViewKind::Ovf;
	const OvfPageInfo ovf = inspector.inspectOvfPage (vol, pg, iopage, false);
	ovfChunkIndex = ovf.chunkIndex;
	bmap.assign (static_cast<size_t> (vol.ioPageSize ()), 1);
	ovfHdrVis = std::min (ovf.hdrBytes, vol.userSize ());
	if (ovfHdrVis > 0)
	  {
	    std::memset (bmap.data (), 5, static_cast<size_t> (ovfHdrVis));
	  }
	int payEnd = ovfHdrVis;
	if (ovf.lengthKnown)
	  {
	    payEnd = std::min (vol.userSize (), ovf.hdrBytes + ovf.usedBytes);
	  }
	else if (ovf.nextPageId >= 0)
	  {
	    payEnd = vol.userSize ();
	  }
	if (payEnd > ovfHdrVis)
	  {
	    std::memset (bmap.data () + ovfHdrVis, 0, static_cast<size_t> (payEnd - ovfHdrVis));
	  }
	del = 0;
	dead = 0;
      }
    else if (!isSlottedDataPage (pr->ptype))
      {
	pageKind = PageViewKind::NonSlotted;
	return false;
      }
    else
      {
	const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (iopage + prv);
	if (sp->num_slots < 0 || sp->num_slots > vol.userSize () / static_cast<int> (sizeof (SPAGE_SLOT)))
	  {
	    pageKind = PageViewKind::CorruptHeader;
	    return false;
	  }
	pageKind = PageViewKind::Slotted;

	bmap.assign (static_cast<size_t> (vol.ioPageSize ()), 3);
	std::memset (bmap.data (), 5, sizeof (SPAGE_HEADER));
	if (sp->offset_to_free_area >= 0 && sp->offset_to_free_area <= vol.userSize ())
	  {
	    const int dirStart = vol.userSize () - sp->num_slots * static_cast<int> (sizeof (SPAGE_SLOT));
	    const int end = std::max (dirStart, sp->offset_to_free_area);
	    std::memset (bmap.data () + sp->offset_to_free_area, 1,
	                 static_cast<size_t> (end - sp->offset_to_free_area));
	    if (dirStart >= 0 && dirStart <= vol.userSize ())
	      {
		std::memset (bmap.data () + dirStart, 2, static_cast<size_t> (vol.userSize () - dirStart));
	      }
	  }
	for (int i = 0; i < sp->num_slots; i++)
	  {
	    const auto *sl
		= reinterpret_cast<const SPAGE_SLOT *> (iopage + prv + vol.userSize () - sizeof (SPAGE_SLOT)) - i;
	    if (sl->offset_to_record > 0 && sl->offset_to_record < static_cast<unsigned> (vol.userSize ()))
	      {
		const int off = static_cast<int> (sl->offset_to_record);
		int len = static_cast<int> (sl->record_length);
		if (off + len > vol.userSize ())
		  {
		    len = vol.userSize () - off;
		  }
		std::memset (bmap.data () + off, (i == hlSlot) ? 4 : 0, static_cast<size_t> (len));
		if (i == hlSlot)
		  {
		    const int de = vol.userSize () - (i + 1) * static_cast<int> (sizeof (SPAGE_SLOT));
		    if (de >= 0)
		      {
			std::memset (bmap.data () + de, 4, sizeof (SPAGE_SLOT));
		      }
		  }
	      }
	  }
	inspector.countPageDeadStats (vol, iopage, del, dead);
      }

    const int per = kPageCellBytes;
    for (int ci = 0; ci < ncells; ci++)
      {
	const long off = static_cast<long> (ci + pageScrollBase) * per;
	const size_t c = static_cast<size_t> (row0 * w_ + ci);
	if (off >= vol.userSize ())
	  {
	    glyph_[c] = ' ';
	    continue;
	  }
	int cnt6[6] = { 0, 0, 0, 0, 0, 0 };
	const long e2 = std::min (off + per, static_cast<long> (vol.userSize ()));
	for (long k2 = off; k2 < e2; k2++)
	  {
	    cnt6[bmap[static_cast<size_t> (k2)] % 6]++;
	  }
	int best = 0;
	for (int k2 = 1; k2 < 6; k2++)
	  {
	    if (cnt6[k2] > cnt6[best])
	      {
		best = k2;
	      }
	  }
	if (isOvfPage && off == 0 && ovfHdrVis > 0)
	  {
	    best = 5;
	  }
	glyph_[c] = 'b';
	aux_[c] = 0;
	color_[c] = static_cast<char> (best + 10);
      }
    perOut = per;
    return true;
  }

  void
  PreviewPanel::fillPageBytes (Volume &vol, const FileRegistry &files, const RecordInspector &inspector,
                               bool residencyOn, long pg, int hlSlot, int pageScrollBase, int pageTone,
                               PanelGen gen, const char *preReadPage)
  {
    const bool resAvail = residencyOn && vol.residency ().available ();
    const unsigned resGen = vol.residencyGen ();
    const uint64_t volInst = vol.instanceId ();
    if (cachedLevel_ == 1 && cachedVolId_ == vol.volId () && cachedVolInst_ == volInst && cachedKey_ == pg
        && cachedHl_ == hlSlot && cachedBase_ == pageScrollBase && cachedTone_ == pageTone
        && cachedResAvail_ == resAvail && cachedResGen_ == resGen && pageCacheGen_ == gen)
      {
	return;
      }
    std::fill (glyph_.begin (), glyph_.end (), ' ');
    std::fill (color_.begin (), color_.end (), 0);
    std::fill (aux_.begin (), aux_.end (), 0);
    std::fill (rbg_.begin (), rbg_.end (), 0);
    nfoot_ = 0;
    hlCell = -1;
    isOvfPage = false;
    isOosPage = false;
    ovfChunkIndex = -1;
    bytesPerCell = 0;
    footVal[0] = 0;
    footVal[1] = 0;
    pageKind = PageViewKind::Empty;
    pagePtype = 0;
    mismatchVolId = -1;
    mismatchPageId = -1;

    std::vector<char> iopage;
    const char *pageData = preReadPage;
    if (pageData == nullptr)
      {
	iopage.resize (static_cast<size_t> (vol.ioPageSize ()));
	if (!vol.readIoPage (static_cast<PAGEID> (pg), iopage.data ()))
	  {
	    invalidateCache ();
	    pageKind = PageViewKind::ReadFailed;
	    bytesPerCell = 0;
	    return;
	  }
	pageData = iopage.data ();
      }

    long del = 0, dead = 0;
    int perCell = 0;
    const int grows = (rows_ > 2) ? (rows_ - 2) : 1;
    if (!buildPageByteGrid (vol, files, inspector, residencyOn, pageData, pg, hlSlot, 0, grows, pageScrollBase,
                            pageTone, del, dead, perCell))
      {
	const PageViewKind failedKind = pageKind;
	const int failedPtype = pagePtype;
	invalidateCache ();
	pageKind = failedKind;
	pagePtype = failedPtype;
	bytesPerCell = 0;
	return;
      }
    bytesPerCell = perCell;
    footVal[0] = del;
    footVal[1] = dead;
    cachedVolId_ = vol.volId ();
    cachedVolInst_ = volInst;
    cachedKey_ = pg;
    cachedHl_ = hlSlot;
    cachedLevel_ = 1;
    cachedBase_ = pageScrollBase;
    cachedTone_ = pageTone;
    cachedResAvail_ = resAvail;
    cachedResGen_ = resGen;
    pageCacheGen_ = gen;
  }

  void
  PreviewPanel::printRow (int row, bool scrollMarkerAtEnd) const
  {
    if (nfoot_ > 0 && row >= rows_ - nfoot_)
      {
	const int fi = row - (rows_ - nfoot_);
	if (footVal[fi] > 0)
	  {
	    std::printf ("%s%-*.*s\033[0m", (fi == 1) ? "\033[41;97m" : "\033[43;30m", w_, w_, foot_[fi].c_str ());
	  }
	else
	  {
	    std::printf ("\033[38;5;%dm%-*.*s\033[0m", (fi == 1) ? 131 : 245, w_, w_, foot_[fi].c_str ());
	  }
	return;
      }

    for (int i = 0; i < w_; i++)
      {
	const int c = row * w_ + i;
	const size_t ci = static_cast<size_t> (c);
	const bool asScrollMarker = (scrollMarkerAtEnd && i == w_ - 1);
	const char g = asScrollMarker ? '+' : glyph_[ci];
	const char col = asScrollMarker ? 0 : color_[ci];
	const bool hl = (c == hlCell);

	if (!rbg_.empty ())
	  {
	    std::fputs ((g == ' ' || g == '\0') ? "\033[49m"
	                    : (rbg_[ci] == 2)   ? "\033[48;5;240m"
	                    : (rbg_[ci] == 1)   ? "\033[48;5;237m"
	                                        : "\033[49m",
	                stdout);
	  }
	if (hl)
	  {
	    std::fputs (ansi::kCursorSgr, stdout);
	  }
	if (col == kColorDim && !hl && g != ' ' && g != '\0')
	  {
	    const char *s = (g == 'b')   ? FileTypeInfo::brailleRamp (static_cast<int> (aux_[ci]) % 5)
			    : (g == '#') ? "#"
			    : (g == 'E') ? "E"
			    : (g == '?') ? "?"
					 : "\xe2\xa0\x82";
	    std::printf ("\033[38;5;240m%s", s);
	    continue;
	  }

	switch (g)
	  {
	  case 'b':
	    if (col >= 10 && col <= 15)
	      {
		static const char *const kBc[6] = { nullptr,
		                                    "\033[38;5;242m\xe2\xa0\xa4",
		                                    "\033[38;5;245m\xe2\xa0\x9b",
		                                    "\033[38;5;131m\xe2\xa0\xb6",
		                                    "\033[44;37m\xe2\xa0\xbf\033[49m",
		                                    "\033[35m\xe2\xa0\x89" };
		if (col == 10)
		  {
		    char recSgr[24];
		    recFg.formatSgr (recSgr, sizeof (recSgr));
		    std::printf ("%s\xe2\xa0\xbf", recSgr);
		  }
		else
		  {
		    std::fputs (kBc[col - 10], stdout);
		  }
	      }
	    else
	      {
		static constexpr int kCol[6] = { 34, 32, 31, 31, 35, 37 };
		static constexpr int kColAlt[4] = { 36, 35, 91, 91 };
		const char *ramp = FileTypeInfo::brailleRamp (static_cast<int> (aux_[ci]) % 5);
		if (col == kColorOosLight || col == kColorOosDark)
		  {
		    std::printf ("\033[38;5;%dm%s", (col == kColorOosDark) ? 172 : 215, ramp);
		  }
		else if (col >= 20 && col <= 25)
		  {
		    std::printf ("\033[38;5;%dm%s", FileTypeInfo::filePaletteColor (col - 20), ramp);
		  }
		else if (col >= 30 && col <= 33)
		  {
		    std::printf ("\033[%dm%s", kColAlt[col - 30], ramp);
		  }
		else
		  {
		    std::printf ("\033[%dm%s", kCol[static_cast<int> (col) % 6], ramp);
		  }
	      }
	    break;
	  case '#':
	    std::printf ("%s#", hl ? "" : "\033[38;5;238m");
	    break;
	  case '_':
	    std::printf ("%s\xe2\xa0\x82", hl ? "" : "\033[38;5;208m");
	    break;
	  case '.':
	    if (col >= 10 && col <= 15)
	      {
		goto label_text;
	      }
	    std::printf ("%s\xe2\xa0\x82", hl ? "" : "\033[38;5;242m");
	    break;
	  case 'E':
	    std::printf ("%sE", hl ? "" : "\033[31m");
	    break;
	  case '?':
	    std::printf ("%s?", hl ? "" : "\033[38;5;243m");
	    break;
	  default:
	  label_text:
	    if (g > ' ' && g < 0x7f)
	      {
		static constexpr int kClsFg[6] = { 32, 34, 36, 33, 37, 35 };
		static constexpr int kKFg[6] = { 34, 32, 31, 31, 35, 37 };
		const int cc = (col >= 10 && col <= 15) ? kClsFg[col - 10]
		    : (col >= 0 && col <= 5)            ? kKFg[static_cast<int> (col)]
							: 0;
		if (cc > 0)
		  {
		    std::printf ("\033[%dm%c", cc, g);
		  }
		else
		  {
		    std::printf ("\033[2;38;5;245m%c\033[0m", g);
		  }
	      }
	    else
	      {
		std::putchar (' ');
	      }
	    break;
	  }

	if (hl)
	  {
	    std::fputs ("\033[49;22m", stdout);
	  }
      }
    std::fputs ("\033[0m", stdout);
  }
} // namespace cub_volmap
