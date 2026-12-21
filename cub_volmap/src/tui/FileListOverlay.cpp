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

#include "tui/FileListOverlay.hpp"
#include "core/FormatUtil.hpp"
#include "tui/GridWindow.hpp"
#include "tui/TerminalGuard.hpp"

#include <cstdio>
#include <unordered_map>

namespace cub_volmap
{
  namespace
  {
    struct OidKey
    {
      int32_t pageid;
      int16_t slotid;
      int16_t volid;

      bool operator== (const OidKey &o) const noexcept
      {
	return pageid == o.pageid && slotid == o.slotid && volid == o.volid;
      }
    };

    struct OidKeyHash
    {
      size_t operator() (const OidKey &k) const noexcept
      {
	const uint64_t v = (static_cast<uint64_t> (static_cast<uint32_t> (k.pageid)) << 32)
			   | (static_cast<uint64_t> (static_cast<uint16_t> (k.slotid)) << 16)
			   | static_cast<uint64_t> (static_cast<uint16_t> (k.volid));
	return std::hash<uint64_t>{}(v);
      }
    };
  } // namespace

  void FileListOverlay::rebuild (const Volume &vol, const FileRegistry &files)
  {
    const int nfiles = files.count ();
    rows_.clear ();
    fileToRow_.assign (static_cast<size_t> (nfiles), 0);

    const auto &owners = vol.read ().owner;
    for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
      {
	const int ow = owners[static_cast<size_t> (s)];
	if (ow < 0 || ow >= nfiles)
	  {
	    continue;
	  }
	if (fileToRow_[static_cast<size_t> (ow)] == 0)
	  {
	    rows_.push_back (FileListRow{ow, static_cast<long> (s), 1});
	    fileToRow_[static_cast<size_t> (ow)] = static_cast<int> (rows_.size ());
	  }
	else
	  {
	    rows_[static_cast<size_t> (fileToRow_[static_cast<size_t> (ow)] - 1)].sectCount++;
	  }
      }

    /* Group by object (class_oid): leader keeps physical first-sector order,
     * class mates follow as heap -> indexes -> overflows (O(n) via hash map). */
    if (rows_.size () > 1)
      {
	std::unordered_map<OidKey, std::vector<size_t>, OidKeyHash> groups;
	groups.reserve (rows_.size ());
	for (size_t j = 0; j < rows_.size (); j++)
	  {
	    const OID cid = files[rows_[j].fileIdx].classOid;
	    if (!OID_ISNULL (&cid))
	      {
		groups[OidKey{cid.pageid, cid.slotid, cid.volid}].push_back (j);
	      }
	  }

	std::vector<FileListRow> grouped;
	grouped.reserve (rows_.size ());
	std::vector<char> used (rows_.size (), 0);

	for (size_t i1 = 0; i1 < rows_.size (); i1++)
	  {
	    if (used[i1])
	      {
		continue;
	      }
	    used[i1] = 1;
	    grouped.push_back (rows_[i1]);
	    const OID c1 = files[rows_[i1].fileIdx].classOid;
	    if (OID_ISNULL (&c1))
	      {
		continue;
	      }
	    const auto it = groups.find (OidKey{c1.pageid, c1.slotid, c1.volid});
	    if (it == groups.end ())
	      {
		continue;
	      }
	    const auto &mates = it->second;
	    for (int rpass = 0; rpass <= 3; rpass++)
	      {
		for (const size_t j1 : mates)
		  {
		    if (used[j1])
		      {
			continue;
		      }
		    const int role = FileTypeInfo::objectRole (files[rows_[j1].fileIdx].ftype);
		    const int bucket = (role >= 0) ? role : 3;
		    if (bucket != rpass)
		      {
			continue;
		      }
		    used[j1] = 1;
		    grouped.push_back (rows_[j1]);
		  }
	      }
	  }
	rows_ = std::move (grouped);
	for (size_t i = 0; i < rows_.size (); i++)
	  {
	    fileToRow_[static_cast<size_t> (rows_[i].fileIdx)] = static_cast<int> (i + 1);
	  }
      }
  }

  int FileListOverlay::rowForFile (int fileIdx) const noexcept
  {
    if (fileIdx < 0 || static_cast<size_t> (fileIdx) >= fileToRow_.size ())
      {
	return -1;
      }
    const int r = fileToRow_[static_cast<size_t> (fileIdx)];
    return (r > 0) ? (r - 1) : -1;
  }

  void FileListOverlay::draw (FileRegistry &files, RecordInspector &inspector, int sel, int scrCols, int scrRows,
			      int innerW, int mapRight, bool leftSide, int mapRows, bool asciiFrame)
  {
    int w = innerW + 4;
    if (w + 10 > scrCols)
      {
	w = kOvMinW + 4;
      }
    int x0 = OverlayLayout::placeX (scrCols, mapRight, w, leftSide, mapRows, scrRows);
    if (x0 < 1)
      {
	x0 = 1;
      }

    int y = 7;
    const int fvN = count ();
    int budget = scrRows - 4 - y - 3;
    if (budget < 3)
      {
	budget = 3;
      }
    if (budget > 18)
      {
	budget = 18;
      }
    if (budget > fvN)
      {
	budget = fvN;
      }

    int top = 0;
    if (fvN > 0 && budget > 0 && sel >= top + budget)
      {
	top = sel - budget + 1;
      }

    char t1[64];
    std::snprintf (t1, sizeof (t1), "files %d (right = sectors)%s", fvN, (top > 0) ? " ..." : "");
    BoxChrome::clearRect (x0, y, w, budget + 4);
    BoxChrome::drawBoxTop (x0, y++, w, t1, true, nullptr, asciiFrame);

    geom_.x0 = x0;
    geom_.w = w;
    geom_.listY0 = y;
    geom_.rows = budget;
    geom_.top = top;

    int namew = w - 8 - 7;
    if (namew < 12)
      {
	namew = 12;
      }
    if (namew > 60)
      {
	namew = 60;
      }

    for (int r = 0; r < budget; r++, y++)
      {
	const int li = top + r;
	FileEntry &f = files[rows_[static_cast<size_t> (li)].fileIdx];
	const int kind = FileTypeInfo::kindIndex (f.ftype);
	const int role = FileTypeInfo::objectRole (f.ftype);
	const int kc = (kind == 0) ? 34 : (kind == 1) ? 32 : (kind == 4) ? 33 : 31;

	std::string name;
	if (OID_ISNULL (&f.classOid))
	  {
	    name = FileTypeInfo::fileTypeName (f.ftype);
	  }
	else if (kind == 1 && role != 2)
	  {
	    name = inspector.resolveIndexName (f);
	  }
	else
	  {
	    name = inspector.resolveClassName (f);
	  }
	if (role == 2)
	  {
	    name += (f.ftype == FILE_OOS) ? " oos" : " ovf";
	  }

	char cnt[16];
	std::snprintf (cnt, sizeof (cnt), "%d", rows_[static_cast<size_t> (li)].sectCount);
	char nbuf[256];
	std::snprintf (nbuf, sizeof (nbuf), "%s", name.c_str ());
	const int clipped = DisplayWidth::clip (nbuf, namew);
	nbuf[clipped] = '\0';
	const int nw = DisplayWidth::measure (nbuf);
	const int pad = (namew > nw) ? (namew - nw) : 0;
	char rowBuf[320];
	std::snprintf (rowBuf, sizeof (rowBuf), "%s%*s %5s", nbuf, pad, "", cnt);

	BoxChrome::drawRowOpen (x0, y, asciiFrame);
	if (f.ftype == FILE_OOS)
	  {
	    std::fputs (ansi::tagOos (asciiFrame), stdout);
	  }
	else if (role == 2)
	  {
	    std::fputs (ansi::tagOvf (asciiFrame), stdout);
	  }
	else if (kind == 0)
	  {
	    std::fputs (ansi::kTagH, stdout);
	  }
	else if (kind == 1)
	  {
	    std::fputs (ansi::kTagI, stdout);
	  }
	else
	  {
	    std::printf ("\033[%dm\xe2\xa0\xbf\033[0m   ", kc);
	  }
	if (li == sel)
	  {
	    std::fputs (ansi::kCursorSgr, stdout);
	  }
	DisplayWidth::putPadded (rowBuf, w - 8);
	BoxChrome::drawRowClose (0, asciiFrame);
	std::fflush (stdout);
      }

    BoxChrome::drawBoxBottom (x0, y++, w, asciiFrame);
    std::printf ("\033[0m\033[%d;%dH\033[38;5;245m", y, x0);
    DisplayWidth::putPadded (" \xe2\x86\x95 file  space/enter jump  f close", w);
    std::fputs ("\033[0m", stdout);
  }

  int FileListOverlay::hitTest (int mx, int my) const noexcept
  {
    if (rows_.empty () || geom_.w <= 0)
      {
	return -1;
      }
    if (mx >= geom_.x0 && mx < geom_.x0 + geom_.w && my >= geom_.listY0 && my < geom_.listY0 + geom_.rows)
      {
	const int pick = geom_.top + (my - geom_.listY0);
	if (pick >= 0 && pick < count ())
	  {
	    return pick;
	  }
      }
    return -1;
  }
} // namespace cub_volmap
