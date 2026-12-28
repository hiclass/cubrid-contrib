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

    if (residencyOn && vol.residency ().available () && p0 < totalPages)
      {
	const long pe = (pEnd > totalPages) ? totalPages : pEnd;
	const long rp = static_cast<long> (vol.residency ().rangeRes (static_cast<size_t> (p0), static_cast<size_t> (pe)));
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

  const char *CellRenderer::glyph (const MapCell &cell) noexcept
  {
    switch (cell.state)
      {
      case ' ':
	return " ";
      case '#':
	return "#";
      case '?':
	return "?";
      case '~':
	return "\xe2\xa0\x92";
      case '.':
      case '_':
	return "\xe2\xa0\x82";
      default:
	return FileTypeInfo::brailleRamp (cell.lvl);
      }
  }

  char CellRenderer::kindLetter (const MapCell &cell, const FileRegistry &files) noexcept
  {
    if (cell.state == '_')
      {
	return '_';
      }
    if (cell.state != 'F' || cell.maj < 0 || cell.maj >= files.count ())
      {
	return ' ';
      }
    const FILE_TYPE ftype = files[cell.maj].ftype;
    const int kind = FileTypeInfo::kindIndex (ftype);
    const char c = (FileTypeInfo::objectRole (ftype) == 2) ? 'o' : (kind >= 0 && kind < 5) ? "dicst"[kind] : 't';
    return cell.tone ? static_cast<char> (c - 'a' + 'A') : c;
  }

  void CellRenderer::paint (const MapCell &cell, const FileRegistry &files, const HighlightState &hl,
			    int style, char *buf, size_t bufsz)
  {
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

  namespace
  {
    struct LegendItem
    {
      const char *sample;
      const char *en;
      const char *ko;
      const char *enBrief;	/* for an 80-column screen */
      const char *koBrief;
    };

    const LegendItem kLegend[] = {
      {"\033[34m\xe2\xa0\xbf\033[36m\xe2\xa0\xbf\033[0m", "data", "\xeb\x8d\xb0\xec\x9d\xb4\xed\x84\xb0", "data", "\xeb\x8d\xb0\xec\x9d\xb4\xed\x84\xb0"},
      {"\033[32m\xe2\xa0\xbf\033[35m\xe2\xa0\xbf\033[0m", "index", "\xec\x9d\xb8\xeb\x8d\xb1\xec\x8a\xa4", "index", "\xec\x9d\xb8\xeb\x8d\xb1\xec\x8a\xa4"},
      {"\033[31m\xe2\xa0\xbf\033[91m\xe2\xa0\xbf\033[0m", "catalog/sys", "\xec\xb9\xb4\xed\x83\x88\xeb\xa1\x9c\xea\xb7\xb8/\xec\x8b\x9c\xec\x8a\xa4\xed\x85\x9c", "cat/sys", "\xec\xb9\xb4\xed\x83\x88\xeb\xa1\x9c\xea\xb7\xb8"},
      {"\033[38;5;215m\xe2\xa0\xbf\033[38;5;172m\xe2\xa0\xbf\033[0m", "oos/ovf", "oos/ovf", "oos/ovf", "oos/ovf"},
      {"\xe2\xa0\xbf\xe2\xa0\xbe\xe2\xa0\xb6\xe2\xa0\xb4\xe2\xa0\xa4", "100..20% allocated", "100..20% \xed\x95\xa0\xeb\x8b\xb9", "alloc", "\xed\x95\xa0\xeb\x8b\xb9"},
      {"\033[38;5;208m\xe2\xa0\x82\033[0m", "reserved", "\xec\x98\x88\xec\x95\xbd\xeb\x90\xa8", "reserved", "\xec\x98\x88\xec\x95\xbd"},
      {"\033[38;5;242m\xe2\xa0\x82\033[0m", "not reserved", "\xeb\xaf\xb8\xec\x98\x88\xec\x95\xbd", "unresv", "\xeb\xaf\xb8\xec\x98\x88\xec\x95\xbd"},
      {"\033[38;5;238m#\033[0m", "metadata", "\xeb\xa9\x94\xed\x83\x80\xeb\x8d\xb0\xec\x9d\xb4\xed\x84\xb0", "meta", "\xeb\xa9\x94\xed\x83\x80"},
      {"?", "unknown", "\xec\x86\x8c\xec\x9c\xa0\xec\x9e\x90 \xeb\xaf\xb8\xec\x83\x81", "unknown", "\xeb\xaf\xb8\xec\x83\x81"},
    };
    constexpr size_t kLegendCount = sizeof (kLegend) / sizeof (kLegend[0]);
    constexpr size_t kLegendKinds = 4;	/* the leading file kinds */
    constexpr size_t kLegendReserved = 5;	/* the two single-dot samples */

    std::string legendItem (const LegendItem &it, bool ko, bool brackets, int repeat, bool brief = false)
    {
      std::string s = brackets ? "[" : "";
      for (int i = 0; i < repeat; i++)
	{
	  s += it.sample;
	}
      return s + (brackets ? "] " : " ") + (brief ? (ko ? it.koBrief : it.enBrief) : (ko ? it.ko : it.en));
    }
  } // namespace

  std::string MapText::legendLine (bool ko, int maxCols)
  {
    /* Too narrow for the whole line: no brackets, then brief words, then drop items from the end. */
    for (int step = 0; step < 3; step++)
      {
	const bool brackets = (step == 0);
	const bool brief = (step == 2);
	std::string line;
	bool all = true;
	for (const LegendItem &it : kLegend)
	  {
	    const std::string next = line + (line.empty () ? "" : brief ? " " : "  ")
				     + legendItem (it, ko, brackets, 1, brief);
	    if (DisplayWidth::measure (next.c_str ()) > maxCols)
	      {
		all = false;
		break;
	      }
	    line = next;
	  }
	if (all)
	  {
	    const std::string note = line + (ko ? "  \033[2m(\xec\x83\x89 \xea\xb5\x90\xeb\x8c\x80 = \xeb\x8b\xa4\xeb\xa5\xb8 \xed\x8c\x8c\xec\x9d\xbc)\033[0m" : "  \033[2m(tone change = other file)\033[0m");
	    return DisplayWidth::measure (note.c_str ()) <= maxCols ? note : line;
	  }
	if (brief)
	  {
	    return line;
	  }
      }
    return {};
  }

  std::string MapText::legendBlock (bool color, bool hasTemp)
  {
    if (!color)
      {
	return std::string ("  [\xe2\xa0\xbf\xe2\xa0\xbe\xe2\xa0\xb6\xe2\xa0\xb4\xe2\xa0\xa4] 100..20% allocated"
			    "  [\xe2\xa0\x82] empty (_ reserved)  [#] metadata  [?] unknown\n"
			    "  d data  i index  c cat  s sys  o oos/ovf")
	       + (hasTemp ? "  t temp" : "") + "  (case change = other file)\n";
      }
    std::string s = " ";
    for (size_t i = 0; i < kLegendCount; i++)
      {
	if (i == kLegendKinds)
	  {
	    s += hasTemp ? "  temp: one color per file  (tone change = other file)\n " : "  (tone change = other file)\n ";
	  }
	/* A single dot is easily taken for a blank, so repeat it. */
	const bool dot = (i == kLegendReserved || i == kLegendReserved + 1);
	s += (i == 0 || i == kLegendKinds ? " " : "  ") + legendItem (kLegend[i], false, true, dot ? 3 : 1);
      }
    return s + "\n";
  }

  std::string MapText::volumeSize (const Volume &vol)
  {
    return FormatUtil::humanBytes (static_cast<int64_t> (vol.totalPages ()) * vol.ioPageSize ());
  }

  std::string MapText::volumeFacts (const Volume &vol, long resSectors, long perPages, bool narrow)
  {
    const std::string cell = FormatUtil::humanBytes (static_cast<int64_t> (perPages) * vol.ioPageSize ());
    const std::string reserved = vol.stabOutOfRange () ? "unknown" : std::to_string (resSectors);
    char b[192];
    std::snprintf (b, sizeof (b),
		   narrow ? "sect %s/%d resv%s  cell %ld pg (%s)" : "sectors %s/%d reserved%s   cell = %ld pages (%s)",
		   reserved.c_str (), vol.nSectTotal (),
		   (vol.stabOutOfRange () && !narrow) ? " (sector table untrusted)" : "", perPages, cell.c_str ());
    return b;
  }

  std::string MapText::volumeStats (const Volume &vol, long resSectors, int64_t alloc, long switches, long unknown,
				    const std::string &switchNote, bool narrow, bool idleKnown)
  {
    const bool untrusted = vol.stabOutOfRange ();
    const int64_t resPages = static_cast<int64_t> (resSectors) * kSectNPages;
    const std::string reserved = untrusted ? "unknown" : std::to_string (resPages);
    const std::string idle = untrusted ? "unknown"
			     : !idleKnown ? "?"
			     : FormatUtil::humanBytes ((resPages > alloc ? resPages - alloc : 0) * vol.ioPageSize ());
    char b[256];
    std::snprintf (b, sizeof (b),
		   narrow ? "pg %s resv / %lld alloc (idle %s)  o-switch %ld%s"
			  : "pages %s reserved / %lld allocated (idle %s)   owner switches %ld%s",
		   reserved.c_str (), static_cast<long long> (alloc), idle.c_str (), switches, switchNote.c_str ());
    std::string s = b;
    if (untrusted)
      {
	s += narrow ? "  unk n/a" : "   unknown n/a";
      }
    else if (unknown > 0 || (unknown == 0 && !narrow))
      {
	s += (narrow ? "  unk " : "   unknown ") + std::to_string (unknown);
      }
    return s;
  }
} // namespace cub_volmap
