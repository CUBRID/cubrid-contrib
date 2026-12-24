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

#include "tui/DrilldownOverlay.hpp"
#include "core/FormatUtil.hpp"
#include "tui/TerminalGuard.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace cub_volmap
{
  int DrilldownOverlay::drawSectorBox (const DrawParams &p, int x0, int y, int w, long sectLo, long sectHi)
  {
    char rng[56] = "";
    if (sectHi > sectLo)
      {
	if (w - 6 >= 28)
	  {
	    std::snprintf (rng, sizeof (rng), " (%ld/%ld in cell)", p.sect - sectLo + 1, sectHi - sectLo + 1);
	  }
	else if (w - 6 >= 18)
	  {
	    std::snprintf (rng, sizeof (rng), " %ld/%ld", p.sect - sectLo + 1, sectHi - sectLo + 1);
	  }
      }
    char t1[96];
    if (p.deepOn && (p.sectDel > 0 || p.sectDead > 0))
      {
	std::snprintf (t1, sizeof (t1), "sector %ld%s  del %ld vac %ld", p.sect, rng, p.sectDel, p.sectDead);
      }
    else
      {
	std::snprintf (t1, sizeof (t1), "sector %ld%s", p.sect, rng);
      }
    BoxChrome::clearRect (x0, y, w, p.sectPanel.rows () + 2);
    char sc1[16];
    std::snprintf (sc1, sizeof (sc1), "%dKB/pg", p.vol.ioPageSize () / 1024);
    BoxChrome::drawBoxTop (x0, y++, w, t1, p.ovFocus == 1, sc1, p.asciiFrame);

    geom_.b1y = y;
    for (int r = 0; r < p.sectPanel.rows (); r++, y++)
      {
	BoxChrome::drawRowOpen (x0, y, p.asciiFrame);
	const bool moreAtEnd = (r == p.sectPanel.rows () - 1 && p.sectGrid.more && p.sectPanel.allocated ());
	p.sectPanel.printRow (r, moreAtEnd);
	BoxChrome::drawRowClose (w - 4 - p.sectPanel.width (), p.asciiFrame);
      }
    BoxChrome::drawBoxBottom (x0, y++, w, p.asciiFrame);
    return y;
  }

  int DrilldownOverlay::drawPageBox (const DrawParams &p, int x0, int y, int w, const SlottedPageInfo &sd)
  {
    char t1[128];
    if (p.residencyOn && p.vol.residency ().available () && p.pg >= 0 && w - 6 >= 34)
      {
	std::snprintf (t1, sizeof (t1), "page %ld (%d/64) res %d/%d", p.pg, static_cast<int> (p.pg % kSectNPages) + 1,
		       static_cast<int> (p.vol.residency ().respg[static_cast<size_t> (p.pg)]),
		       p.vol.ioPageSize () / 4096);
      }
    else if (w - 6 >= 20)
      {
	std::snprintf (t1, sizeof (t1), "page %ld (%d/64)", p.pg, static_cast<int> (p.pg % kSectNPages) + 1);
      }
    else
      {
	std::snprintf (t1, sizeof (t1), "pg .%d", static_cast<int> (p.pg % kSectNPages) + 1);
      }

    if (p.bufmap.isEnabled () && p.bufmap.isLoaded () && p.pg >= 0)
      {
	const BufmapRecord *br = p.bufmap.find (p.vol.volId (), static_cast<PAGEID> (p.pg));
	const size_t tl = std::strlen (t1);
	if (br == nullptr)
	  {
	    std::snprintf (t1 + tl, sizeof (t1) - tl, " buf:-");
	  }
	else
	  {
	    uint64_t disk = LsaUtil::kNull;
	    const char *rel = "";
	    if (br->hdrOk && br->pageLsa != LsaUtil::kNull
		&& p.vol.readRaw (&disk, 8, static_cast<off_t> (p.pg) * p.vol.ioPageSize ()) == 8)
	      {
		const int c = LsaUtil::compare (br->pageLsa, disk);
		rel = (c > 0) ? ((br->flags & kBufrecUnflushed) ? " unflushed" : " unflushed (in DWB?)")
		      : (c < 0) ? " disk-newer!"
		      : ((br->flags & kBufrecUnflushed) ? " flushed" : "");
	      }
	    const char *state = ((br->flags & kBufrecUnflushed) == kBufrecUnflushed) ? "DIRTY+FLUSHING"
				: (br->flags & kBufrecDirty) ? "DIRTY"
				: (br->flags & kBufrecFlushing) ? "FLUSHING" : "clean";
	    std::snprintf (t1 + tl, sizeof (t1) - tl, " buf:%s%s", state, rel);
	  }
      }

    const int grows = (p.pagePanel.rows () > 2) ? (p.pagePanel.rows () - 2) : 1;
    const int gw = (p.pagePanel.width () > 0) ? p.pagePanel.width () : 1;
    p.pageGrid.w = gw;
    p.pageGrid.rows = grows;
    const int bpc = (p.pagePanel.bytesPerCell > 0) ? p.pagePanel.bytesPerCell : kPageCellBytes;
    const int totalCells = std::max (1, (p.vol.userSize () + bpc - 1) / bpc);
    p.pageGrid.clamp (totalCells, -1);

    char sc[24];
    using Kind = PreviewPanel::PageViewKind;
    const Kind pk = p.pagePanel.pageKind;
    if (pk == Kind::Encrypted)
      {
	std::snprintf (sc, sizeof (sc), "TDE");
      }
    else if (pk == Kind::ReadFailed)
      {
	std::snprintf (sc, sizeof (sc), "I/O ERR");
      }
    else if (pk == Kind::HeaderMismatch)
      {
	std::snprintf (sc, sizeof (sc), "ID MISMATCH");
      }
    else if (pk == Kind::CorruptHeader)
      {
	std::snprintf (sc, sizeof (sc), "CORRUPT");
      }
    else if (pk == Kind::NonSlotted)
      {
	signed char pc = -1;
	const std::string tag = FileTypeInfo::pageTypeTag (p.pagePanel.pagePtype, pc);
	std::snprintf (sc, sizeof (sc), "%s", tag.c_str ());
      }
    else if (pk == Kind::Empty || p.pagePanel.bytesPerCell <= 0)
      {
	sc[0] = '\0';
      }
    else if (p.pageGrid.more)
      {
	std::snprintf (sc, sizeof (sc), "%dB +", p.pagePanel.bytesPerCell);
      }
    else
      {
	const int used = 1 + 4 + static_cast<int> (std::strlen (t1));
	if (used + static_cast<int> (std::strlen ("B/cell")) + 6 + 4 <= w - 1)
	  {
	    std::snprintf (sc, sizeof (sc), "%dB/cell", p.pagePanel.bytesPerCell);
	  }
	else
	  {
	    std::snprintf (sc, sizeof (sc), "%dB", p.pagePanel.bytesPerCell);
	  }
      }

    BoxChrome::clearRect (x0, y, w, p.pagePanel.rows () + 2);
    BoxChrome::drawBoxTop (x0, y++, w, t1, p.ovFocus == 2, sc, p.asciiFrame);
    geom_.b2y = y;
    geom_.b2n = p.pagePanel.rows ();

    const bool specialPage = (pk == Kind::Encrypted || pk == Kind::ReadFailed || pk == Kind::HeaderMismatch
			      || pk == Kind::CorruptHeader || pk == Kind::NonSlotted);
    for (int r = 0; r < p.pagePanel.rows (); r++, y++)
      {
	if (specialPage)
	  {
	    if (r == 0)
	      {
		char msg[160];
		if (pk == Kind::Encrypted)
		  {
		    std::snprintf (msg, sizeof (msg), " \033[33mE\033[0m  TDE encrypted page (not decrypted)");
		  }
		else if (pk == Kind::ReadFailed)
		  {
		    std::snprintf (msg, sizeof (msg), " \033[31m!\033[0m  page read failed (I/O error)");
		  }
		else if (pk == Kind::HeaderMismatch)
		  {
		    std::snprintf (msg, sizeof (msg), " \033[31m!\033[0m  page header mismatch (says vol %d page %ld)",
				   p.pagePanel.mismatchVolId, p.pagePanel.mismatchPageId);
		  }
		else if (pk == Kind::CorruptHeader)
		  {
		    std::snprintf (msg, sizeof (msg), " \033[31m!\033[0m  corrupt SPAGE_HEADER (invalid num_slots)");
		  }
		else
		  {
		    signed char pc = -1;
		    const std::string tag = FileTypeInfo::pageTypeTag (p.pagePanel.pagePtype, pc);
		    std::snprintf (msg, sizeof (msg), " \033[38;5;250mnon-slotted %s page\033[0m", tag.c_str ());
		  }
		BoxChrome::drawRow (x0, y, w, msg, p.asciiFrame);
	      }
	    else if (r == p.pagePanel.rows () - 2)
	      {
		const char *note = (pk == Kind::Encrypted)	  ? "\033[38;5;245mciphertext - requires key\033[0m"
				   : (pk == Kind::ReadFailed)	  ? "\033[38;5;245mcheck disk / volume health\033[0m"
				   : (pk == Kind::HeaderMismatch) ? "\033[38;5;245mexpected vol/page id differs from header\033[0m"
				   : (pk == Kind::CorruptHeader)  ? "\033[38;5;245mslot header out of bounds\033[0m"
								  : "\033[38;5;245mno SPAGE slot layout\033[0m";
		BoxChrome::drawRow (x0, y, w, note, p.asciiFrame);
	      }
	    else
	      {
		BoxChrome::drawRow (x0, y, w, "", p.asciiFrame);
	      }
	    continue;
	  }
	if (p.loading)
	  {
	    BoxChrome::drawRow (x0, y, w, "\033[38;5;245mloading...\033[0m", p.asciiFrame);
	  }
	else if (r == p.pagePanel.rows () - 2)
	  {
	    char recSgr[24];
	    p.pagePanel.recFg.formatSgr (recSgr, sizeof (recSgr));
	    char leg[320];
	    if (!sd.ovf && (!sd.slotted || !sd.alloc))
	      {
		const char *msg = sd.readFailed	     ? "\033[31m! page read failed\033[0m"
				  : sd.encrypted     ? "\033[33mE TDE ciphertext (not decrypted)\033[0m"
				  : sd.headerMismatch ? "\033[31m! page header id mismatch\033[0m"
				  : sd.corruptHeader ? "\033[31m! corrupt SPAGE_HEADER (out of bounds)\033[0m"
				  : !sd.alloc        ? "\033[38;5;245munallocated page\033[0m"
						     : "\033[38;5;245mnon-slotted page format\033[0m";
		BoxChrome::drawRow (x0, y, w, msg, p.asciiFrame);
	      }
	    else
	      {
		if (sd.ovf)
		  {
		    std::snprintf (leg, sizeof (leg),
				   "\033[35m\xe2\xa0\x89 hdr %s\xe2\xa0\xbf ovf \033[38;5;242m\xe2\xa0\xa4 free \033[38;5;245m(unslotted)\033[0m",
				   recSgr);
		  }
		else
		  {
		    const char *recLabel = isPageOos (sd.ptype) ? "oos" : "rec";
		    std::snprintf (leg, sizeof (leg),
				   "\033[35m\xe2\xa0\x89 hdr %s\xe2\xa0\xbf %s \033[38;5;242m\xe2\xa0\xa4 free "
				   "\033[38;5;245m\xe2\xa0\x9b dir \033[38;5;131m\xe2\xa0\xb6 frag\033[0m",
				   recSgr, recLabel);
		  }
		BoxChrome::drawRow (x0, y, w, leg, p.asciiFrame);
	      }
	  }
	else if (r == p.pagePanel.rows () - 1)
	  {
	    char st[96];
	    if (sd.ovf && sd.ovfInfo.valid)
	      {
		if (sd.ovfInfo.lengthKnown)
		  {
		    const int pct = (sd.ovfInfo.capBytes > 0)
				      ? (100 * sd.ovfInfo.usedBytes / sd.ovfInfo.capBytes) : 0;
		    std::snprintf (st, sizeof (st), "\033[38;5;245mused %d/%dB (%d%%)\033[0m",
				   sd.ovfInfo.usedBytes, sd.ovfInfo.capBytes, pct);
		  }
		else
		  {
		    std::snprintf (st, sizeof (st), "\033[38;5;245mused ?/%dB\033[0m", sd.ovfInfo.capBytes);
		  }
	      }
	    else
	      {
		std::snprintf (st, sizeof (st), "%sdel%3d\033[0m \xc2\xb7 %svac%3d\033[0m",
			       p.pagePanel.footVal[0] > 0 ? "\033[43;30m" : "\033[38;5;245m",
			       static_cast<int> (p.pagePanel.footVal[0]),
			       p.pagePanel.footVal[1] > 0 ? "\033[41;97m" : "\033[38;5;131m",
			       static_cast<int> (p.pagePanel.footVal[1]));
	      }
	    const std::string both = DisplayWidth::joinPair (w - 4, "", st);
	    BoxChrome::drawRow (x0, y, w, both.c_str (), p.asciiFrame);
	  }
	else
	  {
	    BoxChrome::drawRowOpen (x0, y, p.asciiFrame);
	    p.pagePanel.printRow (r);
	    BoxChrome::drawRowClose (w - 4 - p.pagePanel.width (), p.asciiFrame);
	  }
      }
    BoxChrome::drawBoxBottom (x0, y++, w, p.asciiFrame);
    return y;
  }

  int DrilldownOverlay::drawSlotsBox (const DrawParams &p, int x0, int y, int w, bool hasPage,
				      const std::vector<char> &iop, const SlottedPageInfo &sd)
  {
    static constexpr char kSc2[8] = {'?', 'A', 'H', 'N', 'R', 'B', 'D', 'd'};
    static constexpr int kScol2[8] = {37, 32, 34, 36, 33, 35, 31, 31};

    const bool oosPage = isPageOos (sd.ptype);
    const int gw = OverlayLayout::gridWidth (w - 4);
    int rows3 = 3;
    int leg2 = (w - 4 >= 62 || sd.ovf || oosPage) ? 1 : 2;
    {
      int left = p.scrRows - 4 - y - 2 - kOvMinInfo - (leg2 - 1);
      if (rows3 > left)
	{
	  rows3 = left;
	}
      if (rows3 < 1)
	{
	  if (leg2 > 1)
	    {
	      leg2 = 1;
	      left++;
	    }
	  rows3 = (left >= 1) ? left : 1;
	}
    }

    int base = (rows3 <= 1) ? ((p.ovSlot / gw) * gw) : ((p.ovSlot / gw - 1) * gw);
    if (base < 0 || sd.nsl <= rows3 * gw)
      {
	base = 0;
      }

    char t1[96] = {};
    if (p.loading)
      {
	std::snprintf (t1, sizeof (t1), "slots (loading...)");
      }
    else if (sd.ovf)
      {
	if (base > 0)
	  {
	    std::snprintf (t1, sizeof (t1), "OVF chain %d (from %d)", sd.nsl, base);
	  }
	else if (sd.ovfInfo.valid && sd.ovfInfo.lengthKnown)
	  {
	    if (sd.ovfInfo.chainLen <= 1)
	      {
		std::snprintf (t1, sizeof (t1), "OVF chunk 1/1  %dB", sd.ovfInfo.totalLen);
	      }
	    else
	      {
		std::snprintf (t1, sizeof (t1), "OVF chain %d/%d  %dB",
			       sd.ovfInfo.chunkIndex + 1, sd.ovfInfo.chainLen, sd.ovfInfo.totalLen);
	      }
	  }
	else if (sd.ovfNextPageId >= 0 && sd.ovfNextVolId >= 0)
	  {
	    std::snprintf (t1, sizeof (t1), "OVF chunk  next %d|%d", sd.ovfNextVolId, sd.ovfNextPageId);
	  }
	else
	  {
	    std::snprintf (t1, sizeof (t1), "OVF chunk  next (end)");
	  }
      }
    else if (sd.readFailed)
      {
	std::snprintf (t1, sizeof (t1), "slots n/a - read failed");
      }
    else if (sd.headerMismatch)
      {
	std::snprintf (t1, sizeof (t1), "slots n/a - header mismatch (vol %d page %ld)", sd.hdrVolId, sd.hdrPageId);
      }
    else if (sd.encrypted)
      {
	std::snprintf (t1, sizeof (t1), "slots n/a - TDE encrypted");
      }
    else if (sd.corruptHeader)
      {
	std::snprintf (t1, sizeof (t1), "%sslots CORRUPT (bad SPAGE_HEADER)", oosPage ? "OOS " : "");
      }
    else if (base > 0)
      {
	std::snprintf (t1, sizeof (t1), "%sslots %d (from %d)", oosPage ? "OOS " : "", sd.nsl, base);
      }
    else if (sd.corruptNsl != 0)
      {
	std::snprintf (t1, sizeof (t1), "%sslots %d corrupt?", oosPage ? "OOS " : "", sd.corruptNsl);
      }
    else if (sd.alloc && !sd.slotted)
      {
	signed char pc = -1;
	const std::string tag = FileTypeInfo::pageTypeTag (sd.ptype, pc);
	std::snprintf (t1, sizeof (t1), "slots n/a - %s page", tag.c_str ());
      }
    else
      {
	std::snprintf (t1, sizeof (t1), "%sslots %d%s", oosPage ? "OOS " : "", sd.nsl,
		       (!sd.alloc) ? " (unallocated)" : (sd.nsl == 0) ? " (empty)" : "");
      }

    BoxChrome::clearRect (x0, y, w, rows3 + leg2 + 2);
    BoxChrome::drawBoxTop (x0, y++, w, t1, p.ovFocus == 3, nullptr, p.asciiFrame);
    geom_.b3y = y;
    geom_.b3n = rows3;
    geom_.slotBase = base;
    geom_.nsl = sd.nsl;

    char slotFgSgr[24];
    p.pagePanel.recFg.formatSgr (slotFgSgr, sizeof (slotFgSgr));

    const int prv = userAreaOffset ();
    for (int r = 0; r < rows3; r++, y++)
      {
	BoxChrome::drawRowOpen (x0, y, p.asciiFrame);
	for (int i2 = 0; i2 < gw; i2++)
	  {
	    const int sl = base + r * gw + i2;
	    if (r == rows3 - 1 && i2 == gw - 1 && sd.nsl > base + rows3 * gw)
	      {
		std::fputs ("\033[38;5;245m+", stdout);
	      }
	    else if (sl < sd.nsl && hasPage)
	      {
		const bool cur = (sl == p.ovSlot && p.ovFocus == 3);
		if (sd.ovf)
		  {
		    const bool isHead = (sl == 0 && (sd.ovfInfo.isFirst || sd.ovfInfo.lengthKnown));
		    const char ch = isHead ? 'V' : 'v';
		    const bool isThisPage = (sl == sd.ovfInfo.chunkIndex);
		    if (cur)
		      {
			std::printf ("%s%c\033[0m", ansi::kCursorSgr, ch);
		      }
		    else if (isThisPage)
		      {
			std::printf ("\033[4m%s%c\033[0m", slotFgSgr, ch);
		      }
		    else
		      {
			std::printf ("%s%c\033[0m", slotFgSgr, ch);
		      }
		  }
		else
		  {
		    const auto *so = reinterpret_cast<const SPAGE_SLOT *> (iop.data () + prv + p.vol.userSize ()
									   - sizeof (SPAGE_SLOT))
				     - sl;
		    const int tt = (so->record_type < 8) ? static_cast<int> (so->record_type) : 0;
		    if (cur)
		      {
			std::fputs (ansi::kCursorSgr, stdout);
		      }
		    if (so->offset_to_record == 0)
		      {
			std::fputs (cur ? "-" : "\033[38;5;238m-", stdout);
		      }
		    else if (oosPage && so->record_type == REC_HOME)
		      {
			if (cur)
			  {
			    std::fputc ('O', stdout);
			  }
			else
			  {
			    std::printf ("%sO", slotFgSgr);
			  }
		      }
		    else if (!oosPage && so->record_type == REC_HOME)
		      {
			if (cur)
			  {
			    std::fputc ('H', stdout);
			  }
			else
			  {
			    std::printf ("%sH", slotFgSgr);
			  }
		      }
		    else
		      {
			if (cur)
			  {
			    std::fputc (kSc2[tt], stdout);
			  }
			else
			  {
			    std::printf ("\033[%dm%c", kScol2[tt], kSc2[tt]);
			  }
		      }
		    if (cur)
		      {
			std::fputs ("\033[0m", stdout);
		      }
		  }
	      }
	    else
	      {
		std::fputs ("\033[0m ", stdout);
	      }
	  }
	BoxChrome::drawRowClose (w - 4 - gw, p.asciiFrame);
      }

    if (!sd.ovf && (!sd.slotted || !sd.alloc))
      {
	const char *msg = sd.readFailed	     ? "\033[31m! page read failed\033[0m"
			  : sd.encrypted     ? "\033[33mE TDE ciphertext (not decrypted)\033[0m"
			  : sd.headerMismatch ? "\033[31m! page header id mismatch\033[0m"
			  : sd.corruptHeader ? "\033[31m! corrupt SPAGE_HEADER (out of bounds)\033[0m"
			  : !sd.alloc	     ? "\033[38;5;245munallocated page\033[0m"
					     : "\033[38;5;245mnon-slotted page format\033[0m";
	BoxChrome::drawRow (x0, y++, w, msg, p.asciiFrame);
	if (leg2 > 1)
	  {
	    BoxChrome::drawRow (x0, y++, w, "", p.asciiFrame);
	  }
      }
    else if (sd.ovf)
      {
	char leg3[128];
	std::snprintf (leg3, sizeof (leg3),
		       (w - 4 >= 32)
			 ? "%sV\033[0m head  %sv\033[0m cont  \033[38;5;245m(16KB unslotted)\033[0m"
			 : "%sV\033[0m head %sv\033[0m cont (ovf)",
		       slotFgSgr, slotFgSgr);
	BoxChrome::drawRow (x0, y++, w, leg3, p.asciiFrame);
      }
    else if (oosPage)
      {
	char leg3[128];
	std::snprintf (leg3, sizeof (leg3),
		       (w - 4 >= 44)
			 ? "%sO\033[0m oos-chunk  \033[31mD\033[0m mk-del  \033[31md\033[0m del-us  \033[38;5;238m-\033[0m free"
			 : "%sO\033[0m oos \033[31mD\033[0m/\033[31md\033[0m del \033[38;5;238m-\033[0m free",
		       slotFgSgr);
	BoxChrome::drawRow (x0, y++, w, leg3, p.asciiFrame);
      }
    else if (leg2 == 1 && w - 4 >= 62)
      {
	char leg3[192];
	std::snprintf (leg3, sizeof (leg3),
		       "%sH\033[0m home \033[36mN\033[0m new \033[33mR\033[0m rel "
		       "\033[35mB\033[0m big \033[31mD\033[0m mk-del \033[31md\033[0m del-us "
		       "\033[32mA\033[0m asgn \033[38;5;238m-\033[0m free \033[37m?\033[0m unk",
		       slotFgSgr);
	BoxChrome::drawRow (x0, y++, w, leg3, p.asciiFrame);
      }
    else if (leg2 == 1)
      {
	char leg3[160];
	std::snprintf (leg3, sizeof (leg3),
		       "%sH\033[0m \033[36mN\033[0m \033[33mR\033[0m \033[35mB\033[0m "
		       "\033[31mD\033[0m \033[31md\033[0m \033[32mA\033[0m \033[38;5;238m-\033[0m "
		       "\033[37m?\033[0m\033[38;5;245m  slot kinds\033[0m",
		       slotFgSgr);
	BoxChrome::drawRow (x0, y++, w, leg3, p.asciiFrame);
      }
    else
      {
	char leg3[128];
	std::snprintf (leg3, sizeof (leg3),
		       "%sH\033[0m home \033[36mN\033[0m new \033[33mR\033[0m rel \033[35mB\033[0m big \033[32mA\033[0m asgn",
		       slotFgSgr);
	BoxChrome::drawRow (x0, y++, w, leg3, p.asciiFrame);
	BoxChrome::drawRow (x0, y++, w,
			    "\033[31mD\033[0m mk-del \033[31md\033[0m del-us "
			    "\033[38;5;238m-\033[0m freed \033[37m?\033[0m unk",
			    p.asciiFrame);
      }

    BoxChrome::drawBoxBottom (x0, y++, w, p.asciiFrame);
    return y;
  }

  int DrilldownOverlay::drawInfoBox (int x0, int y, int w, const std::string &info, int scrRows, bool asciiFrame)
  {
    if (info.empty () || w < 8 || y + 3 > scrRows - 3)
      {
	return y;
      }
    int infRows = scrRows - 4 - y - 2;
    if (infRows > 5)
      {
	infRows = 5;
      }
    if (infRows < 1)
      {
	infRows = 1;
      }

    BoxChrome::clearRect (x0, y, w, infRows + 2);
    BoxChrome::drawBoxTop (x0, y++, w, "info", false, nullptr, asciiFrame);

    const char *p2 = info.c_str ();
    for (int r2 = 0; r2 < infRows; r2++, y++)
      {
	const char *nl = std::strchr (p2, '\n');
	size_t seg = (nl != nullptr) ? static_cast<size_t> (nl - p2) : std::strlen (p2);
	char line[200];
	if (seg >= sizeof (line) - 4)
	  {
	    seg = sizeof (line) - 4;
	  }
	std::memcpy (line, p2, seg);
	line[seg] = '\0';
	int take = DisplayWidth::clip (line, w - 4);
	line[take] = '\0';
	const char *nextP = p2 + take;
	if (nl != nullptr && nextP == nl)
	  {
	    nextP++;
	  }
	if (r2 == infRows - 1 && *nextP != '\0' && w >= 6)
	  {
	    take = DisplayWidth::clip (line, w - 6);
	    line[take] = '\0';
	    if (take < static_cast<int> (sizeof (line)) - 3)
	      {
		line[take++] = ' ';
		line[take++] = '+';
		line[take] = '\0';
	      }
	  }
	p2 = nextP;
	BoxChrome::drawRow (x0, y, w, line, asciiFrame);
      }
    BoxChrome::drawBoxBottom (x0, y, w, asciiFrame);
    return y + 1;
  }

  void DrilldownOverlay::draw (const DrawParams &p)
  {
    const int w = p.pagePanel.width () + 4;
    const long sectLo = (p.cellP0 >= 0) ? (p.cellP0 / kSectNPages) : p.sect;
    const long sectHi = (p.cellP0 >= 0 && p.cellNPg > 0) ? ((p.cellP0 + p.cellNPg - 1) / kSectNPages) : p.sect;
    const int x0 = OverlayLayout::placeX (p.scrCols, p.mapRight, w, p.leftSide, p.mapRows, p.scrRows);
    int y = (p.scrRows >= 7 + kOvMinTotal + 4) ? 7 : 4;

    std::vector<char> iop;
    bool hasPage = false;
    SlottedPageInfo sd;
    if (p.loading)
      {
	sd.alloc = true;
      }
    else
      {
	iop.resize (static_cast<size_t> (p.vol.ioPageSize ()));
	if (p.preReadValid && p.preReadPage != nullptr)
	  {
	    std::memcpy (iop.data (), p.preReadPage, iop.size ());
	    hasPage = true;
	  }
	else
	  {
	    hasPage = (p.pg >= 0 && p.vol.readIoPage (static_cast<PAGEID> (p.pg), iop.data ()));
	  }
	if (hasPage)
	  {
	    sd = p.inspector.probeSlotDir (p.vol, p.pg, iop.data ());
	  }
	else
	  {
	    sd.alloc = p.vol.isPageAllocated (p.pg);
	    if (sd.alloc && p.pg >= 0)
	      {
		sd.readFailed = true;
	      }
	  }
      }

    geom_ = OverlayGeometry{};
    geom_.x0 = x0;
    geom_.y0 = y;

    y = drawSectorBox (p, x0, y, w, sectLo, sectHi);
    y = drawPageBox (p, x0, y, w, sd);
    y = drawSlotsBox (p, x0, y, w, hasPage, iop, sd);
    geom_.y1 = y - 1;
    std::string infoText = p.info;
    if (p.vol.isUnsupportedVersion ())
      {
	const std::string banner = "! "
				   + VolumeLayoutDetector::unsupportedBanner (p.vol.detectedVersion (),
									      p.vol.appliedSpec ());
	infoText = infoText.empty () ? banner : (banner + "\n" + infoText);
      }
    y = drawInfoBox (x0, y, w, infoText, p.scrRows, p.asciiFrame);
    if (y - 1 > geom_.y1)
      {
	geom_.y1 = y - 1;
      }
  }
} // namespace cub_volmap
