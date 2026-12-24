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

#include "core/FormatUtil.hpp"

#include <cstdio>
#include <cstring>
#include <sys/stat.h>

namespace cub_volmap
{
  int64_t LsaUtil::pageId (uint64_t raw) noexcept
  {
    return (raw == kNull) ? -1 : static_cast<int64_t> (static_cast<int64_t> (raw << 16) >> 16);
  }

  int LsaUtil::offset (uint64_t raw) noexcept
  {
    return (raw == kNull) ? -1 : static_cast<int> (static_cast<int16_t> (raw >> 48));
  }

  std::string LsaUtil::toString (uint64_t raw)
  {
    if (raw == kNull)
      {
	return "-";
      }
    char buf[48];
    std::snprintf (buf, sizeof (buf), "%lld|%d", static_cast<long long> (pageId (raw)), offset (raw));
    return buf;
  }

  int LsaUtil::compare (uint64_t a, uint64_t b) noexcept
  {
    const int64_t pa = pageId (a);
    const int64_t pb = pageId (b);
    if (pa != pb)
      {
	return (pa < pb) ? -1 : 1;
      }
    const int oa = offset (a);
    const int ob = offset (b);
    return (oa < ob) ? -1 : (oa > ob);
  }

  uint64_t LsaUtil::headerLsaForCache (const char *iopage) noexcept
  {
    uint64_t raw = 0;
    std::memcpy (&raw, iopage + offsetof (FILEIO_PAGE_RESERVED, lsa), sizeof (raw));
    if (raw == kNull || (pageId (raw) == -2 && offset (raw) == -2))
      {
	return 0; // never cache NULL_LSA or PGBUF_TEMP_LSA
      }
    return raw;
  }

  std::string FormatUtil::humanBytes (int64_t nbytes)
  {
    static const char *const kUnits[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double> (nbytes);
    int u = 0;
    while (v >= 1024.0 && u < 4)
      {
	v /= 1024.0;
	u++;
      }
    char buf[32];
    if (v == static_cast<double> (static_cast<long long> (v)))
      {
	std::snprintf (buf, sizeof (buf), "%lld%s", static_cast<long long> (v), kUnits[u]);
      }
    else
      {
	std::snprintf (buf, sizeof (buf), "%.1f%s", v, kUnits[u]);
      }
    return buf;
  }

  std::string FormatUtil::jsonEscape (const std::string &in)
  {
    std::string out;
    out.reserve (in.size () + 8);
    const size_t n = in.size ();
    for (size_t i = 0; i < n;)
      {
	const unsigned char c0 = static_cast<unsigned char> (in[i]);
	if (c0 == '"' || c0 == '\\')
	  {
	    out.push_back ('\\');
	    out.push_back (static_cast<char> (c0));
	    i++;
	  }
	else if (c0 < 0x20 || c0 == 0x7F)
	  {
	    char esc[8];
	    std::snprintf (esc, sizeof (esc), "\\u%04x", c0);
	    out.append (esc);
	    i++;
	  }
	else if (c0 < 0x80)
	  {
	    out.push_back (static_cast<char> (c0));
	    i++;
	  }
	else
	  {
	    size_t seqLen = 0;
	    if ((c0 >= 0xC2 && c0 <= 0xDF) && i + 1 < n)
	      {
		const unsigned char c1 = static_cast<unsigned char> (in[i + 1]);
		if ((c1 & 0xC0) == 0x80)
		  {
		    seqLen = 2;
		  }
	      }
	    else if ((c0 >= 0xE0 && c0 <= 0xEF) && i + 2 < n)
	      {
		const unsigned char c1 = static_cast<unsigned char> (in[i + 1]);
		const unsigned char c2 = static_cast<unsigned char> (in[i + 2]);
		if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && !(c0 == 0xE0 && c1 < 0xA0)
		    && !(c0 == 0xED && c1 >= 0xA0))
		  {
		    seqLen = 3;
		  }
	      }
	    else if ((c0 >= 0xF0 && c0 <= 0xF4) && i + 3 < n)
	      {
		const unsigned char c1 = static_cast<unsigned char> (in[i + 1]);
		const unsigned char c2 = static_cast<unsigned char> (in[i + 2]);
		const unsigned char c3 = static_cast<unsigned char> (in[i + 3]);
		if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80 && !(c0 == 0xF0 && c1 < 0x90)
		    && !(c0 == 0xF4 && c1 > 0x8F))
		  {
		    seqLen = 4;
		  }
	      }

	    if (seqLen > 0)
	      {
		out.append (in, i, seqLen);
		i += seqLen;
	      }
	    else
	      {
		char esc[8];
		std::snprintf (esc, sizeof (esc), "\\u%04x", c0);
		out.append (esc);
		i++;
	      }
	  }
      }
    return out;
  }

  const char *FormatUtil::basenameOf (const char *path) noexcept
  {
    if (path == nullptr)
      {
	return "";
      }
    const char *b = std::strrchr (path, '/');
    return (b != nullptr) ? (b + 1) : path;
  }

  bool FormatUtil::sameDir (const char *a, const char *b)
  {
    struct stat sa, sb;
    return stat (a, &sa) == 0 && stat (b, &sb) == 0 && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
  }

  int DisplayWidth::clip (const char *t, int cols, int *outWidth) noexcept
  {
    int i = 0;
    int w = 0;
    if (t == nullptr)
      {
	if (outWidth != nullptr)
	  {
	    *outWidth = 0;
	  }
	return 0;
      }
    while (t[i] != '\0')
      {
	if (t[i] == '\033')
	  {
	    while (t[i] != '\0' && t[i] != 'm')
	      {
		i++;
	      }
	    if (t[i] == 'm')
	      {
		i++;
	      }
	    continue;
	  }
	const unsigned char c0 = static_cast<unsigned char> (t[i]);
	int nb = 1;
	int cw = 1;
	if ((c0 & 0xF8) == 0xF0)
	  {
	    nb = 4;
	    cw = 2;
	  }
	else if ((c0 & 0xF0) == 0xE0)
	  {
	    nb = 3;
	    cw = (c0 != 0xE2 && c0 != 0xE1) ? 2 : 1;
	  }
	else if ((c0 & 0xE0) == 0xC0)
	  {
	    nb = 2;
	    cw = 1;
	  }
	for (int k = 1; k < nb; k++)
	  {
	    if (t[i + k] == '\0')
	      {
		nb = k;
		break;
	      }
	  }
	if (cols >= 0 && w + cw > cols)
	  {
	    break;
	  }
	i += nb;
	w += cw;
      }
    if (outWidth != nullptr)
      {
	*outWidth = w;
      }
    return i;
  }

  int DisplayWidth::measure (const char *text) noexcept
  {
    int w = 0;
    (void) clip (text, -1, &w);
    return w;
  }

  void DisplayWidth::putPadded (const char *t, int cols)
  {
    int w = 0;
    const int nbytes = clip (t, cols, &w);
    const bool hadSgr = (t != nullptr && std::memchr (t, '\033', static_cast<size_t> (nbytes)) != nullptr);
    if (t != nullptr && nbytes > 0)
      {
	std::fwrite (t, 1, static_cast<size_t> (nbytes), stdout);
      }
    if (hadSgr)
      {
	std::fputs (ansi::kReset, stdout);
      }
    for (; w < cols; w++)
      {
	std::putchar (' ');
      }
  }

  std::string DisplayWidth::joinPair (int innerCols, const char *lhs, const char *rhs)
  {
    const std::string l = (lhs != nullptr) ? lhs : "";
    if (rhs == nullptr || rhs[0] == '\0')
      {
	return l;
      }
    const int lw = measure (l.c_str ());
    const int rw = measure (rhs);
    const int pad = innerCols - lw - rw;
    if (pad < 1)
      {
	return l;
      }
    std::string out = l;
    out.append (static_cast<size_t> (pad), ' ');
    out.append (rhs);
    return out;
  }

  std::string HangulMapper::toKeys (unsigned int cp)
  {
    static const char *const kJamoKeys[51] = {
      "r", "R", "rt", "s", "sw", "sg", "e", "E", "f", "fr", "fa", "fq", "ft", "fx", "fv", "fg",
      "a", "q", "Q", "qt", "t", "T", "d", "w", "W", "c", "z", "x", "v", "g",
      "k", "o", "i", "O", "j", "p", "u", "P", "h", "hk", "ho", "hl", "y",
      "n", "nj", "np", "nl", "b", "m", "ml", "l"
    };
    static const char *const kChoKeys[19] = {
      "r", "R", "s", "e", "E", "f", "a", "q", "Q", "t", "T", "d", "w", "W", "c", "z", "x", "v", "g"
    };
    static const char *const kJongKeys[28] = {
      "", "r", "R", "rt", "s", "sw", "sg", "e", "f", "fr", "fa", "fq", "ft", "fx", "fv", "fg",
      "a", "q", "qt", "t", "T", "d", "w", "c", "z", "x", "v", "g"
    };

    if (cp >= 0x3131 && cp <= 0x3163)
      {
	return kJamoKeys[cp - 0x3131];
      }
    if (cp >= 0xAC00 && cp <= 0xD7A3)
      {
	const unsigned int sy = cp - 0xAC00;
	return std::string (kChoKeys[sy / 588]) + kJamoKeys[30 + (sy % 588) / 28] + kJongKeys[sy % 28];
      }
    return {};
  }

  int FileTypeInfo::kindIndex (FILE_TYPE t) noexcept
  {
    switch (t)
      {
      case FILE_HEAP:
      case FILE_HEAP_REUSE_SLOTS:
      case FILE_MULTIPAGE_OBJECT_HEAP:
      case FILE_OOS:
	return 0;
      case FILE_BTREE:
      case FILE_BTREE_OVERFLOW_KEY:
	return 1;
      case FILE_CATALOG:
      case FILE_EXTENDIBLE_HASH:
      case FILE_EXTENDIBLE_HASH_DIRECTORY:
	return 2;
      case FILE_TRACKER:
      case FILE_DROPPED_FILES:
      case FILE_VACUUM_DATA:
	return 3;
      default:
	return 4;
      }
  }

  int FileTypeInfo::objectRole (FILE_TYPE t) noexcept
  {
    switch (t)
      {
      case FILE_HEAP:
      case FILE_HEAP_REUSE_SLOTS:
	return 0;
      case FILE_BTREE:
	return 1;
      case FILE_MULTIPAGE_OBJECT_HEAP:
      case FILE_BTREE_OVERFLOW_KEY:
      case FILE_OOS:
	return 2;
      default:
	return -1;
      }
  }

  const char *FileTypeInfo::fileTypeName (FILE_TYPE t) noexcept
  {
    switch (t)
      {
      case FILE_TRACKER:
	return "TRACKER";
      case FILE_HEAP:
	return "HEAP";
      case FILE_HEAP_REUSE_SLOTS:
	return "HEAP_REUSE";
      case FILE_MULTIPAGE_OBJECT_HEAP:
	return "MULTIPAGE_OBJ";
      case FILE_BTREE:
	return "BTREE";
      case FILE_BTREE_OVERFLOW_KEY:
	return "BTREE_OVF_KEY";
      case FILE_EXTENDIBLE_HASH:
	return "EHASH";
      case FILE_EXTENDIBLE_HASH_DIRECTORY:
	return "EHASH_DIR";
      case FILE_CATALOG:
	return "CATALOG";
      case FILE_DROPPED_FILES:
	return "DROPPED_FILES";
      case FILE_VACUUM_DATA:
	return "VACUUM_DATA";
      case FILE_QUERY_AREA:
	return "QUERY_AREA";
      case FILE_TEMP:
	return "TEMP";
      case FILE_OOS:
	return "OOS";
      default:
	return "UNKNOWN";
      }
  }

  std::string FileTypeInfo::pageTypeTag (int ptype, signed char &colorOut)
  {
    colorOut = -1;
    switch (ptype)
      {
      case PAGE_HEAP:
	colorOut = 0;
	return "heap";
      case PAGE_BTREE:
	colorOut = 1;
	return "btree";
      case PAGE_OVERFLOW:
	colorOut = 4;
	return "overflow";
      case PAGE_CATALOG:
	colorOut = 2;
	return "catalog";
      case PAGE_FTAB:
	return "ftab";
      case PAGE_EHASH:
	return "ehash";
      case PAGE_QRESULT:
	return "qresult";
      case PAGE_VOLHEADER:
	return "volhdr";
      case PAGE_VOLBITMAP:
	return "volbmp";
      case PAGE_AREA:
	return "area";
      case PAGE_LOG:
	return "log";
      case PAGE_DROPPED_FILES:
	return "dropped";
      case PAGE_VACUUM_DATA:
	return "vacuum";
      case PAGE_OOS:
	colorOut = 4;
	return "oos";
      default:
	return "unknown(" + std::to_string (ptype) + ")";
      }
  }

  bool FileTypeInfo::isValidAnchor (int anchorType) noexcept
  {
    return anchorType >= 1 && anchorType <= 4;
  }

  const char *FileTypeInfo::plainFamily (int kind) noexcept
  {
    static const char *const kFamily[5] = {"@08", "/\\X", "+=*", "$", "~"};
    return kFamily[(kind >= 0 && kind < 5) ? kind : 4];
  }

  const char *FileTypeInfo::brailleRamp (int level) noexcept
  {
    static const char *const kRamp[5] = {
      "\xe2\xa0\xbf", "\xe2\xa0\xbe", "\xe2\xa0\xb6", "\xe2\xa0\xb4", "\xe2\xa0\xa4"
    };
    return kRamp[(level >= 0 && level < 5) ? level : 0];
  }

  int FileTypeInfo::filePaletteColor (int index) noexcept
  {
    static const int kPalette[6] = {109, 143, 138, 73, 180, 103};
    return kPalette[(index >= 0) ? (index % 6) : 0];
  }
} // namespace cub_volmap
