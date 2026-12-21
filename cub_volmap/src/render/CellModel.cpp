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

#include "render/CellModel.hpp"
#include "core/FormatUtil.hpp"

#include <cstdio>
#include <cstring>

namespace cub_volmap
{
  MapCell CellRenderer::classify (const Volume &vol, const FileRegistry &files, bool residencyOn,
				  const BufferPoolSnapshot &bufmap, bool scanActive, const HighlightState &hl,
				  long p0, long perPages, long totalPages, int &prevMaj, int &tone, bool toneBefore)
  {
    MapCell out;
    out.p0 = p0;
    long pEnd = p0 + perPages;

    if (residencyOn && !vol.residency ().resPrefix.empty () && p0 < totalPages)
      {
	const long pe = (pEnd > totalPages) ? totalPages : pEnd;
	const auto &rpfx = vol.residency ().resPrefix;
	const long rp = static_cast<long> (rpfx[static_cast<size_t> (pe)])
			- static_cast<long> (rpfx[static_cast<size_t> (p0)]);
	const int sub = vol.ioPageSize () / 4096;
	const double rr = (pe > p0) ? (static_cast<double> (rp) / (static_cast<double> (pe - p0) * sub)) : 0.0;
	out.resBg = static_cast<signed char> ((rr >= 0.8) ? 1 : (rr >= 0.3) ? 0 : -1);
      }

    if (vol.hwmPage () >= 0 && static_cast<long> (vol.hwmPage ()) >= p0
	&& static_cast<long> (vol.hwmPage ()) < p0 + perPages)
      {
	out.hwm = 1;
      }

    if (bufmap.isEnabled () && bufmap.isLoaded () && vol.bufmap ().available () && p0 < totalPages)
      {
	const long pe = (pEnd > totalPages) ? totalPages : pEnd;
	const auto &bm = vol.bufmap ();
	out.nbufCell = static_cast<long> (bm.bufPrefix[static_cast<size_t> (pe)])
		       - static_cast<long> (bm.bufPrefix[static_cast<size_t> (p0)]);
	out.ndirtyCell = static_cast<long> (bm.dirtyPrefix[static_cast<size_t> (pe)])
			 - static_cast<long> (bm.dirtyPrefix[static_cast<size_t> (p0)]);
	out.bufBg = static_cast<signed char> ((out.ndirtyCell > 0) ? 2 : (out.nbufCell > 0) ? 1 : 0);
      }

    if (p0 >= totalPages)
      {
	out.tone = static_cast<signed char> (tone);
	return out;
      }
    if (pEnd > totalPages)
      {
	pEnd = totalPages;
      }

    const auto &r = vol.read ();
    const bool chainOn = hl.chain.activeFor (vol.volId ());
    bool hasNonSysUnowned = false;
    for (long p = p0; p < pEnd;)
      {
	const DKNSECTS sec = static_cast<DKNSECTS> (p / kSectNPages);
	const int bit = static_cast<int> (p % kSectNPages);
	int span = kSectNPages - bit;
	if (span > static_cast<int> (pEnd - p))
	  {
	    span = static_cast<int> (pEnd - p);
	  }
	out.npagesCell += span;
	const size_t sid = static_cast<size_t> (sec);
	if (r.stab[sid])
	  {
	    const uint64_t m = (span >= kSectNPages) ? ~static_cast<uint64_t> (0)
						     : (((static_cast<uint64_t> (1) << span) - 1) << bit);
	    out.nresPages += span;
	    out.nalloc += __builtin_popcountll (r.pagebm[sid] & m);
	    if (chainOn && sid < hl.chain.jumpBitmap.size () && (hl.chain.jumpBitmap[sid] & m) != 0)
	      {
		out.chj = 1;
	      }
	    if (r.owner[sid] < 0 && !vol.isSystemSector (sec))
	      {
		hasNonSysUnowned = true;
	      }
	    if (out.maj < 0 && r.owner[sid] >= 0)
	      {
		out.maj = r.owner[sid];
	      }
	  }
	p += span;
      }

    if (toneBefore && out.maj >= 0)
      {
	if (prevMaj >= 0 && out.maj != prevMaj)
	  {
	    tone ^= 1;
	  }
	prevMaj = out.maj;
      }
    out.tone = static_cast<signed char> (tone);
    if (!toneBefore && out.maj >= 0)
      {
	if (prevMaj >= 0 && out.maj != prevMaj)
	  {
	    tone ^= 1;
	  }
	prevMaj = out.maj;
      }

    if (vol.stabOutOfRange () && out.maj < 0)
      {
	out.state = scanActive ? '~' : '?';
      }
    else if (out.nresPages == 0)
      {
	out.state = '.';
      }
    else if (out.maj < 0 && p0 <= static_cast<long> (vol.sysLastPage ()))
      {
	out.state = '#';
      }
    else if (out.maj < 0 && !hasNonSysUnowned)
      {
	out.state = '_';
      }
    else if (scanActive && out.maj < 0 && hasNonSysUnowned)
      {
	out.state = '~';
      }
    else if (out.maj < 0 && hasNonSysUnowned)
      {
	out.state = '?';
      }
    else if (out.maj < 0 || out.maj >= files.count ())
      {
	out.state = scanActive ? '~' : '?';
      }
    else if (out.nalloc * 50 < out.npagesCell)
      {
	out.state = '_';
      }
    else
      {
	const double fill = (out.npagesCell > 0) ? (static_cast<double> (out.nalloc) / static_cast<double> (out.npagesCell)) : 0.0;
	out.state = 'F';
	out.kind = FileTypeInfo::kindIndex (files[out.maj].ftype);
	out.ovf = static_cast<signed char> (FileTypeInfo::objectRole (files[out.maj].ftype) == 2 ? 1 : 0);
	out.lvl = (fill >= 0.9) ? 0 : (fill >= 0.7) ? 1 : (fill >= 0.5) ? 2 : (fill >= 0.3) ? 3 : 4;
      }
    return out;
  }

  void FgColor::formatSgr (char *buf, size_t sz) const noexcept
  {
    if (is256)
      {
	std::snprintf (buf, sz, "\033[38;5;%dm", code);
      }
    else
      {
	std::snprintf (buf, sz, "\033[%dm", code);
      }
  }

  FgColor CellRenderer::fileFgColor (const FileRegistry &files, int ownerIdx, int tone) noexcept
  {
    if (ownerIdx < 0 || ownerIdx >= files.count ())
      {
	return {37, false};
      }
    const FILE_TYPE ftype = files[ownerIdx].ftype;
    if (FileTypeInfo::objectRole (ftype) == 2)
      {
	return {tone ? 172 : 215, true};
      }
    const int kind = FileTypeInfo::kindIndex (ftype);
    if (kind == 2 || kind == 3)
      {
	return {tone ? 91 : 31, false};
      }
    if (kind == 4)
      {
	return {FileTypeInfo::filePaletteColor (ownerIdx), true};
      }
    const int col = (kind == 0) ? (tone ? 36 : 34) : (tone ? 35 : 32);
    return {col, false};
  }

  void CellRenderer::paint (const MapCell &cell, const FileRegistry &files, const HighlightState &hl,
			    bool plain, int style, char *buf, size_t bufsz)
  {
    if (plain)
      {
	char out = cell.state;
	if (cell.state == 'F')
	  {
	    const char *fam = FileTypeInfo::plainFamily (cell.kind);
	    out = fam[cell.maj % static_cast<int> (std::strlen (fam))];
	  }
	else if (cell.state == ' ')
	  {
	    out = ' ';
	  }
	std::snprintf (buf, bufsz, "%c", out);
	return;
      }

    const char *bg = "";
    if (cell.resBg == 1)
      {
	bg = "\033[48;5;240m";
      }
    else if (cell.resBg == 0)
      {
	bg = "\033[48;5;237m";
      }
    else if (cell.hwm)
      {
	bg = "\033[48;5;24m";
      }
    if (cell.bufBg == 2)
      {
	bg = "\033[48;5;53m";
      }
    else if (cell.bufBg == 1)
      {
	bg = "\033[48;5;23m";
      }

    if (cell.state == 'F' && cell.maj >= 0 && cell.maj < files.count ())
      {
	bool marked = false;
	if (hl.markClassOn && OID_EQ (&files[cell.maj].classOid, &hl.markClass))
	  {
	    marked = true;
	  }
	else if ((hl.focusFile >= 0 && cell.maj == hl.focusFile) || (hl.markFile >= 0 && cell.maj == hl.markFile))
	  {
	    marked = true;
	  }
	if (marked)
	  {
	    const int role = FileTypeInfo::objectRole (files[cell.maj].ftype);
	    if (cell.resBg == 1)
	      {
		bg = (role == 2) ? "\033[48;5;136m" : (role == 1) ? "\033[48;5;28m" : "\033[48;5;26m";
	      }
	    else if (cell.resBg == 0)
	      {
		bg = (role == 2) ? "\033[48;5;130m" : (role == 1) ? "\033[48;5;25m" : "\033[48;5;19m";
	      }
	    else
	      {
		bg = (role == 2) ? "\033[48;5;94m" : (role == 1) ? "\033[48;5;22m" : "\033[48;5;17m";
	      }
	  }
      }

    if (cell.chj)
      {
	bg = "\033[48;5;52m";
      }
    else if (bg[0] == '\0' && cell.resBg == -1 && (style & kPaintBgReset))
      {
	bg = "\033[49m";
      }

    int n = 0;
    if (style & kPaintLeadReset)
      {
	n = std::snprintf (buf, bufsz, "\033[0m");
      }

    switch (cell.state)
      {
      case ' ':
	std::snprintf (buf + n, bufsz - static_cast<size_t> (n), "%s ", bg);
	break;
      case '.':
	std::snprintf (buf + n, bufsz - static_cast<size_t> (n), "%s\033[38;5;242m\xe2\xa0\x82", bg);
	break;
      case '#':
	std::snprintf (buf + n, bufsz - static_cast<size_t> (n), "%s\033[38;5;238m#", bg);
	break;
      case '~':
	std::snprintf (buf + n, bufsz - static_cast<size_t> (n), "%s\033[38;5;238m\xe2\xa0\x92", bg);
	break;
      case '_':
	std::snprintf (buf + n, bufsz - static_cast<size_t> (n), "%s\033[38;5;208m\xe2\xa0\x82", bg);
	break;
      case '?':
	std::snprintf (buf + n, bufsz - static_cast<size_t> (n), "%s\033[38;5;%dm?", bg,
		       (style & kPaintDarkQmark) ? 238 : 243);
	break;
      default:
	if (hl.focusFile >= 0 && cell.maj != hl.focusFile
	    && !(hl.markClassOn && cell.maj >= 0 && cell.maj < files.count ()
		 && OID_EQ (&files[cell.maj].classOid, &hl.markClass)))
	  {
	    std::snprintf (buf + n, bufsz - static_cast<size_t> (n), "%s\033[38;5;238m%s", bg,
			   FileTypeInfo::brailleRamp (cell.lvl));
	  }
	else
	  {
	    char fgSgr[24];
	    fileFgColor (files, cell.maj, cell.tone).formatSgr (fgSgr, sizeof (fgSgr));
	    std::snprintf (buf + n, bufsz - static_cast<size_t> (n), "%s%s%s", bg, fgSgr,
			   FileTypeInfo::brailleRamp (cell.lvl));
	  }
	break;
      }

    if ((cell.hwm || cell.bufBg > 0) && cell.resBg != 1 && cell.resBg != 0 && (style & kPaintBgReset))
      {
	const size_t ln = std::strlen (buf);
	std::snprintf (buf + ln, bufsz - ln, "\033[49m");
      }
  }

  int CellRenderer::mapToneAt (const Volume &vol, const FileRegistry &files, bool residencyOn,
			       const BufferPoolSnapshot &bufmap, bool scanActive, const HighlightState &hl,
			       int cellIdx, long perPages, long totalPages, int *majOut)
  {
    int prevMaj = -1;
    int tone = 0;
    MapCell cell;
    for (int c = 0; c <= cellIdx; c++)
      {
	cell = classify (vol, files, residencyOn, bufmap, scanActive, hl,
			 static_cast<long> (c) * perPages, perPages, totalPages, prevMaj, tone, true);
      }
    if (majOut != nullptr)
      {
	*majOut = cell.maj;
      }
    return cell.tone;
  }
} // namespace cub_volmap
