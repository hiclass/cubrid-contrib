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

#include "render/BatchReporter.hpp"
#include "core/FormatUtil.hpp"
#include "render/CellModel.hpp"

#include <algorithm>
#include <functional>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

namespace cub_volmap
{
  namespace
  {
    constexpr double kMB = 1024.0 * 1024.0;

    /* All sizes are in MB; zero is a dash so that the values stand out. */
    std::string mb (int64_t bytes)
    {
      if (bytes <= 0)
	{
	  return "-";
	}
      const double v = static_cast<double> (bytes) / kMB;
      if (v < 0.05)
	{
	  return "<0.1";
	}
      char b[32];
      std::snprintf (b, sizeof (b), "%.1f", v);
      return b;
    }

    std::string pct (int64_t part, int64_t whole)
    {
      if (part <= 0 || whole <= 0)
	{
	  return "-";
	}
      char b[32];
      std::snprintf (b, sizeof (b), "%.1f", 100.0 * static_cast<double> (part) / static_cast<double> (whole));
      return b;
    }

    long maxTotalPages (const std::vector<VolumeStat> &stats)
    {
      long n = 1;
      for (const VolumeStat &st : stats)
	{
	  n = std::max<long> (n, st.vol->totalPages ());
	}
      return n;
    }

    std::string realPath (const std::string &p)
    {
      char b[PATH_MAX];
      return realpath (p.c_str (), b) != nullptr ? b : p;
    }

  /* The box around one volume: labels at the left of the top, at the right of the bottom. */
  class Frame
  {
    public:
      Frame (FILE *fp, int width, bool color)
	: fp_ (fp), width_ (width), edge_ (color ? "\033[38;5;240m" : ""), bold_ (color ? ansi::kBold : ""),
	  reset_ (color ? ansi::kReset : "")
      {
      }
      /* RIGHT labels stand at the right end; the path is cut for them unless too little of it is left. */
      bool fits (const std::string &label, const std::vector<std::string> &right) const
      {
	return DisplayWidth::measure (label.c_str ()) + 4 + rightWidth (right) <= width_ + 1;
      }
      void top (const std::string &label, const std::vector<std::string> &right = {}) const
      {
	const bool keep = fits (label, right) || width_ - 3 - rightWidth (right) >= 32;
	const std::vector<std::string> r = keep ? right : std::vector<std::string> ();
	const std::string l = fit (label, r.empty () ? width_ - 4 : width_ - 3 - rightWidth (r));
	std::fprintf (fp_, "%s╭┤%s %s%s%s %s├%s%s%s╮%s\n", edge_, reset_, bold_, l.c_str (), reset_, edge_,
		      rule (width_ - 2 - DisplayWidth::measure (l.c_str ()) - rightWidth (r)).c_str (), labels (r).c_str (), edge_, reset_);
      }
      void bottom (const std::vector<std::string> &right) const
      {
	std::fprintf (fp_, "%s╰%s%s%s╯%s\n", edge_, rule (width_ + 2 - rightWidth (right)).c_str (), labels (right).c_str (),
		      edge_, reset_);
      }
      /* TEXT takes COLS columns. */
      void row (const std::string &text, int cols) const
      {
	std::fprintf (fp_, "%s│%s %s%*s %s│%s\n", edge_, reset_, text.c_str (), std::max (0, width_ - cols), "", edge_, reset_);
      }

    private:
      FILE *fp_;
      int width_;
      const char *edge_;
      const char *bold_;
      const char *reset_;

      static int rightWidth (const std::vector<std::string> &right)
      {
	int w = right.empty () ? 0 : static_cast<int> (right.size ()) - 1;
	for (const std::string &r : right)
	  {
	    w += DisplayWidth::measure (r.c_str ()) + 4;
	  }
	return w;
      }
      std::string labels (const std::vector<std::string> &right) const
      {
	std::string out;
	for (const std::string &r : right)
	  {
	    out += std::string (out.empty () ? "" : "─") + "┤" + reset_ + " " + r + " " + edge_ + "├";
	  }
	return out;
      }
      static std::string rule (int cols)
      {
	std::string line;
	for (int i = 0; i < cols; i++)
	  {
	    line += "─";
	  }
	return line;
      }
      /* Cut the front of the path, never the volume id. */
      static std::string fit (const std::string &label, int room)
      {
	if (static_cast<int> (label.size ()) <= room || DisplayWidth::measure (label.c_str ()) <= room)
	  {
	    return label;
	  }
	const size_t colon = label.find (": ");
	const std::string head = colon == std::string::npos ? "" : label.substr (0, colon + 2);
	const int tail = std::max (1, room - 2 - static_cast<int> (head.size ()));
	/* Whole characters only: a path can hold any UTF-8 text. */
	size_t from = head.size ();
	while (from < label.size () && DisplayWidth::measure (label.c_str () + from) > tail)
	  {
	    from++;
	    while (from < label.size () && (static_cast<unsigned char> (label[from]) & 0xC0) == 0x80)
	      {
		from++;
	      }
	  }
	return head + ".." + label.substr (from);
      }
  };

    /* "allocated .. reserved .. unreserved .. total .. MB" with the same columns for every volume. */
    class Figures
    {
      public:
	Figures (const std::vector<VolumeStat> &stats, int room) : room_ (room)
	{
	  int64_t all = 0;
	  for (const VolumeStat &st : stats)
	    {
	      all += st.sizeBytes ();
	    }
	  numW_ = mb (all).size ();
	}

	/* Reserved is what the sector table says, so it includes the volume header's sectors. */
	std::string text (const VolumeStat &st) const
	{
	  const int64_t unreserved = st.unreserved * st.sectorBytes ();
	  const std::string v[4] = {mb (st.allocBytes ()), st.trusted ? mb (st.sizeBytes () - unreserved) : "?",
				    st.trusted ? mb (unreserved) : "?", mb (st.sizeBytes ())};
	  static const char *const names[4] = {"allocated", "reserved", "unreserved", "total"};
	  std::string padded, plain;
	  for (int i = 0; i < 4; i++)
	    {
	      const std::string head = std::string (i > 0 ? "  " : "") + names[i] + " ";
	      padded += head + std::string (numW_ - std::min (numW_, v[i].size ()), ' ') + v[i];
	      plain += head + v[i];
	    }
	  return (static_cast<int> (padded.size ()) + 3 <= room_ ? padded : plain) + " MB";
	}

      private:
	size_t numW_ = 0;
	int room_;
    };

    std::string volumeLabel (const VolumeStat &st)
    {
      return std::string (st.vol->isPurposeUnknown () ? "unknown " : st.vol->isTempPurpose () ? "temp " : "perm ") + std::to_string (static_cast<int> (st.vol->volId ()));
    }

    /* Lines of the default map, in the column order of the kind table. */
    enum Lane { Meta, CatSys, Data, Ovf, Index, Temp, Unknown, Unreserved, LaneCount };
    const char *const kLaneNames[LaneCount] = {"meta", "cat/sys", "data", "oos/ovf", "index", "temp", "unknown", "unresv"};
    const char *const kLaneTones[LaneCount][2] = {{"\033[38;5;238m", "\033[38;5;238m"}, {"\033[31m", "\033[91m"},
      {"\033[34m", "\033[36m"}, {"\033[38;5;215m", "\033[38;5;172m"}, {"\033[32m", "\033[35m"},
      {"\033[33m", "\033[93m"}, {"\033[1m", "\033[1m"}, {"\033[38;5;242m", "\033[38;5;242m"}};

    int laneOf (const FileEntry &f)
    {
      const FILE_TYPE t = f.ftype;
      if (f.systemOvf)
	{
	  return CatSys;
	}
      static const int byKind[4] = {Data, Index, CatSys, CatSys};
      const int ki = FileTypeInfo::kindIndex (t);
      return FileTypeInfo::objectRole (t) == 2 ? static_cast<int> (Ovf) : ki >= 0 && ki < 4 ? byKind[ki] : static_cast<int> (Temp);
    }

    /* Pages of one cell by lane, and the first file seen in each. */
    struct LaneCell
    {
      long res[LaneCount] = {0};
      long use[LaneCount] = {0};
      int file[LaneCount];
      long sysOvf = 0;		/* the part of res[CatSys] in overflow and OOS files */
      bool meta = false;

      LaneCell ()
      {
	std::fill (file, file + LaneCount, -1);
      }
    };

    /* A cell smaller than a sector has one owner. */
    LaneCell tallyPages (const FileRegistry &files, const MapCell &cell, long pages)
    {
      LaneCell c;
      if (cell.maj >= 0 && cell.maj < files.count ())
	{
	  const int l = laneOf (files[cell.maj]);
	  c.res[l] = cell.npagesCell;
	  c.use[l] = cell.nalloc;
	  c.file[l] = cell.maj;
	  c.sysOvf = files[cell.maj].systemOvf ? cell.npagesCell : 0;
	}
      else if (cell.state == '_')
	{
	  c.res[Meta] = cell.npagesCell;	/* rest of the volume header's sector */
	}
      c.meta = cell.state == '#';
      c.res[Meta] = c.meta ? pages : c.res[Meta];
      c.res[Unknown] = cell.state == '?' ? pages : 0;
      c.res[Unreserved] = cell.state == '.' ? pages : 0;
      return c;
    }

    /* Every kind in the cell gets its mark, not only the largest. */
    LaneCell tallySectors (const FileRegistry &files, const VolumeStat &st, long p0, long p1)
    {
      LaneCell c;
      const auto &r = st.vol->read ();
      for (long s = p0 / kSectNPages; s * kSectNPages < p1; s++)
	{
	  const size_t sid = static_cast<size_t> (s);
	  const int o = r.owner[sid];
	  if (st.trusted && !r.stab[sid])
	    {
	      c.res[Unreserved] += kSectNPages;
	    }
	  else if (o >= 0 && o < files.count ())
	    {
	      const int l = laneOf (files[o]);
	      c.res[l] += kSectNPages;
	      c.use[l] += r.alloc[sid];
	      c.file[l] = c.file[l] < 0 ? o : c.file[l];
	      c.sysOvf += files[o].systemOvf ? kSectNPages : 0;
	    }
	  else if (st.trusted && st.vol->isSystemSector (static_cast<DKNSECTS> (s)))
	    {
	      c.meta = true;
	      c.res[Meta] += kSectNPages;
	    }
	  else
	    {
	      c.res[Unknown] += kSectNPages;
	    }
	}
      return c;
    }

    /* Mark of lane L in the cell, or nullptr; TAKEN when a lane before it has one. */
    const char *laneGlyph (const LaneCell &c, int l, bool taken)
    {
      if (l == Meta && c.meta)
	{
	  return "#";
	}
      if (l == Unreserved)
	{
	  return c.res[l] > 0 && !taken ? "⠂" : nullptr;
	}
      if (l == Unknown)
	{
	  return c.res[l] > 0 ? "?" : nullptr;
	}
      if (c.res[l] <= 0)
	{
	  return nullptr;
	}
      const double f = static_cast<double> (c.use[l]) / static_cast<double> (c.res[l]);
      return c.use[l] == 0 ? "⠂" : FileTypeInfo::brailleRamp (f >= 0.9 ? 0 : f >= 0.7 ? 1 : f >= 0.5 ? 2 : f >= 0.3 ? 3 : 4);
    }

    const char *cellBackground (const MapCell &cell)
    {
      return cell.bufBg == 2 ? "\033[48;5;53m" : cell.bufBg == 1 ? "\033[48;5;23m"
	     : cell.resBg == 1 ? "\033[48;5;240m" : cell.resBg == 0 ? "\033[48;5;237m" : "";
    }

    std::string mbRange (const Volume &vol, long from, long to)
    {
      const auto one = [&vol] (long page)
      {
	const double v = static_cast<double> (page) * vol.ioPageSize () / kMB;
	char buf[32];
	std::snprintf (buf, sizeof (buf), v == std::floor (v) ? "%.0f" : "%.2f", v);
	return std::string (buf);
      };
      return one (from) + ".." + one (to) + " MB";
    }

    /* One kind of the table under the maps. */
    struct KindColumn
    {
      std::string head;
      std::string tones;
      std::string letters;		/* KindStat letters summed here; '#' volume header and sector table, '?' no owner */
      std::vector<int64_t> reserved;
      std::vector<int64_t> allocated;
      int64_t sum = 0;
      int64_t used = 0;
      bool any = false;			/* some volume has space of this kind, even if not counted in the sums */
      int files = 0;
    };
    using TableRows = std::vector<std::vector<std::string>>;

    void addToColumns (std::vector<KindColumn> &cols, char letter, int64_t bytes, int64_t allocBytes, bool trusted)
    {
      for (KindColumn &c : cols)
	{
	  if (c.letters.find (letter) != std::string::npos)
	    {
	      c.reserved.back () += bytes;
	      c.allocated.back () += allocBytes;
	      c.used += trusted ? allocBytes : 0;
	      c.sum += trusted ? bytes : 0;
	      c.any = c.any || bytes > 0;
	    }
	}
    }

    std::string valueShare (int64_t part, int64_t whole)
    {
      if (part <= 0 || whole <= 0)
	{
	  return mb (part);
	}
      const double p = 100.0 * static_cast<double> (part) / static_cast<double> (whole);
      char b[16];
      std::snprintf (b, sizeof (b), "%.0f", p);
      return mb (part) + " (" + (p < 0.5 ? "<1" : b) + "%)";
    }

    /* Reserved: a kind's share of the row, the sum's share of the file size; below it how much of that is allocated. */
    void addPair (TableRows &rows, const std::vector<KindColumn> &cols, const std::string &label, const std::string &sum,
		  int64_t size, bool trusted, const std::function<int64_t (const KindColumn &)> &res,
		  const std::function<int64_t (const KindColumn &)> &used)
    {
      std::vector<std::string> top = {label}, below = {" allocated"};
      int64_t all = 0, allUsed = 0;
      for (const KindColumn &c : cols)
	{
	  all += res (c);
	  allUsed += used (c);
	}
      for (const KindColumn &c : cols)
	{
	  /* Without a usable sector table the used size is known, but not what it is a share of. */
	  top.push_back (!trusted && res (c) > 0 ? "?" : c.letters == "#" ? mb (res (c)) : valueShare (res (c), all));
	  below.push_back (used (c) > 0 ? valueShare (used (c), trusted ? res (c) : 0) : "");
	}
      top.insert (top.end (), {sum, mb (size)});
      below.insert (below.end (), {valueShare (allUsed, trusted ? all : 0), ""});
      rows.push_back (top);
      if (allUsed > 0)
	{
	  rows.push_back (below);
	}
    }

    /* Line up the figures and the shares separately, so "(8%)" and "(100%)" do not shift the figure. */
    void alignShares (TableRows &rows)
    {
      for (size_t i = 1; i < rows[0].size (); i++)
	{
	  size_t shareW = 0;
	  for (size_t n = 2; n < rows.size (); n++)
	    {
	      const size_t at = rows[n][i].find (" (");
	      shareW = std::max (shareW, at == std::string::npos ? 0 : rows[n][i].size () - at);
	    }
	  for (size_t n = 2; n < rows.size (); n++)
	    {
	      std::string &cell = rows[n][i];
	      const size_t at = std::min (cell.find (" ("), cell.size ());
	      cell.insert (at, shareW - (cell.size () - at), ' ');
	    }
	}
    }

    struct ColumnFit
    {
      std::vector<size_t> w;		/* content width */
      std::vector<size_t> gap;		/* blanks before the column */
      size_t need = 1;			/* columns of the whole table; one blank at both ends */
    };

    ColumnFit fitColumns (const TableRows &rows, const std::vector<KindColumn> &cols, size_t tableW)
    {
      ColumnFit f;
      f.w.assign (rows[0].size (), 0);
      f.gap.assign (rows[0].size (), 2);
      f.gap[0] = 1;
      for (size_t i = 0; i < f.w.size (); i++)
	{
	  for (const auto &r : rows)
	    {
	      f.w[i] = std::max (f.w[i], r[i].size ());
	    }
	  f.need += f.w[i] + f.gap[i];
	}
      /* When it is tight, the gaps give way first where that costs no colour sample. */
      const size_t last = f.w.size () - 1;
      const auto tighten = [&f, tableW] (size_t i)
      {
	if (f.need > tableW && f.gap[i] > 1)
	  {
	    f.gap[i]--;
	    f.need--;
	  }
      };
      tighten (last - 1);
      tighten (last);
      for (size_t i = 1; i + 1 < last; i++)
	{
	  if (cols[i - 1].tones.empty () || f.w[i] + 1 >= cols[i - 1].head.size () + 4)
	    {
	      tighten (i);
	    }
	}
      /* The columns stay together at the right; only a little more air when there is room. */
      for (int round = 0; round < 2 && f.need + f.w.size () - 1 <= tableW; round++)
	{
	  for (size_t i = 1; i < f.w.size (); i++)
	    {
	      f.gap[i]++;
	      f.need++;
	    }
	}
      f.gap[0] += tableW > f.need ? tableW - f.need : 0;
      return f;
    }

    /* Colour samples stand before the headings when every kind column has room for one. */
    bool samplesFit (const std::vector<KindColumn> &cols, const ColumnFit &fit)
    {
      bool all = true;
      for (size_t i = 0; i < cols.size (); i++)
	{
	  all = all && (cols[i].tones.empty () || fit.w[i + 1] + fit.gap[i + 1] >= cols[i].head.size () + 4);
	}
      return all;
    }
  } // namespace

  BatchReporter::BatchReporter (const Options &opts, VolumeRepository &vols, FileRegistry &files,
				const FileDiscovery &discovery, const BufferPoolSnapshot &bufmap,
				const ProcessMonitor &proc, DiskIoMonitor &io, RecordInspector &inspector)
    : opts_ (opts), vols_ (vols), files_ (files), discovery_ (discovery), bufmap_ (bufmap),
      proc_ (proc), io_ (io), inspector_ (inspector)
  {
  }

  void BatchReporter::printShutdown (FILE *fp) const
  {
    const auto &lg = vols_.logInfo ();
    if (lg.shutdownState == 1)
      {
	return;			/* said on the server line */
      }
    if (lg.shutdownState == 0)
      {
	/* An open log is normal while a server runs, and the server line covers a stopped one. */
	if (std::strcmp (proc_.serverStateName (), "unknown") == 0)
	  {
	    std::fprintf (fp, "  log: not shut down cleanly (or a server is still running)\n");
	  }
      }
    else if (vols_.vinfPath ().empty () && !lg.found)
      {
	std::fprintf (fp, "  log: unavailable (no vinf, no _lgat)\n");
      }
    else
      {
	std::fprintf (fp, "  log: %s - shutdown state unknown\n",
		      !lg.release.empty () ? "header fields not recognised" : "active log not found or unreadable");
      }
  }

  void BatchReporter::printEnvironment (FILE *fp) const
  {
    const std::string st = proc_.serverStateDescription (vols_.logInfo ().shutdownState);
    const bool cleanStop = vols_.logInfo ().shutdownState == 1 && proc_.snapshot ().serverPid <= 0;
    std::fprintf (fp, "  process: %s%s\n", st.c_str (), cleanStop ? ", log shut down cleanly" : "");
    const auto &ps = proc_.snapshot ();
    if (!ps.util.empty ())
      {
	char el[32] = "";
	if (ps.utilElapsed >= 0)
	  {
	    std::snprintf (el, sizeof (el), ", %lds", ps.utilElapsed);
	  }
	std::fprintf (fp,
		      "  maintenance: cubrid %s is running on this database (pid %ld%s) - the map is the disk as that run"
		      " leaves it\n",
		      ps.util.c_str (), static_cast<long> (ps.utilPid), el);
      }
    if (io_.hasSample ())
      {
	std::fprintf (fp, "  disk: %s busy %.0f%% during this run, %.1f MB/s%s",
		      io_.deviceName ().c_str (), io_.utilPct (), io_.mbPerSec (),
		      io_.isBusy () ? " (busy: another load is using it)" : "");
	if (io_.hasServerIo ())
	  {
	    std::fprintf (fp, "; cub_server %.1f MB/s", io_.serverMbPerSec ());
	  }
	std::fprintf (fp, "\n");
      }
  }

  void BatchReporter::printDiscovery (FILE *fp) const
  {
    if (discovery_.trackerState () == 1)
      {
	/* Normal case prints nothing: the file count is in the title line. */
	int untracked = 0;
	for (int k = 0; k < files_.count (); k++)
	  {
	    const FileEntry &f = files_[k];
	    if (f.isTombstone () || f.tracked != 0)
	      {
		continue;
	      }
	    const Volume *fv = vols_.findByVolId (f.vfid.volid);
	    if (f.ftype != FILE_TEMP && f.ftype != FILE_QUERY_AREA && (fv == nullptr || !fv->isTempPurpose ()))
	      {
		untracked++;
	      }
	  }
	if (untracked > 0)
	  {
	    std::fprintf (fp, "  files: %d found that the file tracker does not list\n", untracked);
	  }
      }
    else if (discovery_.trackerState () == -1)
      {
	std::fprintf (fp, "  files: file tracker not read (%s) - found by probing the first page of %ld reserved sectors\n",
		      discovery_.trackerWhy ().c_str (), discovery_.probeSectors ());
      }
    else if (discovery_.noTracker ())
      {
	std::fprintf (fp, "  files: found by probing the first page of %ld reserved sectors (--no-tracker)\n",
		      discovery_.probeSectors ());
      }
  }

  void BatchReporter::printSkipped (FILE *fp) const
  {
    const int n = vols_.skippedSelectedCount (opts_.volFilter);
    if (n == 0)
      {
	return;
      }
    std::fprintf (fp, "%sSKIPPED VOLUMES%s  %d skipped, not shown\n",
		  opts_.color ? ansi::kBold : "", opts_.color ? ansi::kReset : "", n);
    for (const auto &sk : vols_.skipped ())
      {
	if (!opts_.volFilter.isSelected (sk.listedVolId))
	  {
	    continue;
	  }
	if (sk.listedVolId < 0)
	  {
	    std::fprintf (fp, "  [%s] %s: %s\n", sk.fromTempScan ? "temp dir" : "chain", sk.path.c_str (),
			  sk.reason.c_str ());
	    continue;
	  }
	std::fprintf (fp, "  [vol %d] %s: %s%s\n", sk.listedVolId, sk.path.c_str (), sk.reason.c_str (),
		      sk.cause == SkipCause::Damaged ? " (damaged header)" : "");
      }
    std::fprintf (fp, "\n");
  }

  void BatchReporter::printFindings (FILE *fp, const DiagnosticReport &report) const
  {
    std::fprintf (fp, "%sFINDINGS%s\n", opts_.color ? ansi::kBold : "", opts_.color ? ansi::kReset : "");
    for (const auto &f : report.findings)
      {
	std::fprintf (fp, "  %s\n", f.humanLine.c_str ());
      }
    for (const auto &n : report.notes)
      {
	std::fprintf (fp, "  note: %s\n", n.humanLine.c_str ());
      }
    if (report.findings.empty ())
      {
	bool hasSweepSkipped = false;
	for (const auto &n : report.notes)
	  {
	    if (n.kind == "sweep_skipped")
	      {
		hasSweepSkipped = true;
		break;
	      }
	  }
	const bool otherUnsupported
	    = vols_.hasUnsupportedVersion () || vols_.hasUnsupportedStorageFormatSelected (VolIdFilter ());
	std::fprintf (fp, "%s\n",
		      (vols_.hasUnsupportedSelected (opts_.volFilter)
		       || vols_.hasUnsupportedStorageFormatSelected (opts_.volFilter))
			? "  no findings (unsupported volume version or storage format - integrity checks skipped)"
		      : otherUnsupported
			? "  no findings (another volume has an unsupported version or storage format - owner checks skipped)"
			: (hasSweepSkipped ? "  no findings (some sectors were not probed; rerun with --full-sweep)"
					   : "  no findings - ownership fully attributed, no skew"));
      }
    std::fprintf (fp, "\n");
  }

  std::vector<std::string> BatchReporter::volumeNotes (const VolumeStat &st, bool sameFmt) const
  {
    std::vector<std::string> out;
    const Volume &v = *st.vol;
    const int64_t psz = v.ioPageSize ();
    if (!st.trusted)
      {
	out.push_back ("sector table not trusted: only the used size is known, left out of the total");
      }
    if (st.trusted && st.unknown > 0)
      {
	out.push_back ("unknown owner " + mb (st.unknown * st.sectorBytes ()) + "MB");
      }
    if (st.unverified > 0)
      {
	out.push_back ("owner not verified " + mb (st.unverified * st.sectorBytes ()) + "MB");
      }
    if (!sameFmt)
      {
	out.push_back ("storage format " + std::to_string (static_cast<int> (v.storageFormat ())));
      }
    if (opts_.residency)
      {
	const int64_t all = static_cast<int64_t> (v.totalPages ()) * (v.ioPageSize () / 4096);
	const std::string share = v.residency ().resTotal > 0 ? pct (v.residency ().resTotal, all) : "0.0";
	out.push_back (v.residency ().available ()
			 ? "in the OS page cache " + share + "%"
			 : "in the OS page cache: unknown (needs file owner or write permission)");
      }
    if (bufmap_.isEnabled () && bufmap_.isLoaded () && v.bufmap ().available () && v.bufmap ().total > 0)
      {
	const auto &bm = v.bufmap ();
	std::string s = "in the buffer pool " + mb (bm.total * psz) + "MB";
	s += bm.dirty > 0 ? ", unflushed " + mb (bm.dirty * psz) : "";
	s += bm.flushing > 0 ? ", flushing " + mb (bm.flushing * psz) : "";
	s += bm.freed > 0 ? ", freed on disk " + mb (bm.freed * psz) : "";
	out.push_back (s);
      }
    if (opts_.deep)
      {
	const auto &ds = v.deep ();
	if (ds.dataPages > 0)
	  {
	    const int64_t data = ds.dataPages * v.userSize ();
	    std::string s = "records " + std::to_string (ds.recs) + " in " + mb (data) + "MB";
	    s += ds.freeBytes > 0 ? ", free inside pages " + mb (ds.freeBytes) + " (" + pct (ds.freeBytes, data) + "%)" : "";
	    s += ds.fwdSlots > 0 ? ", forwarded " + pct (ds.fwdSlots, ds.slots) + "%" : "";
	    out.push_back (s);
	  }
	if (ds.tdeSkipped > 0)
	  {
	    out.push_back ("TDE pages not read " + mb (ds.tdeSkipped * psz) + "MB");
	  }
	if (ds.idMismatch > 0)
	  {
	    out.push_back ("skipped, page id mismatch " + mb (ds.idMismatch * psz) + "MB");
	  }
	if (ds.readFailSects > 0)
	  {
	    out.push_back ("skipped, read failed " + mb (ds.readFailSects * st.sectorBytes ()) + "MB");
	  }
	if (ds.cacheReturned > 0 || ds.cacheKept > 0)
	  {
	    std::string s = "OS page cache:";
	    s += ds.cacheReturned > 0 ? " returned " + mb (ds.cacheReturned) + "MB" : "";
	    s += ds.cacheKept > 0 ? " kept " + mb (ds.cacheKept) + "MB that was there before" : "";
	    out.push_back (s);
	  }
      }
    return out;
  }

  std::vector<KindStat> BatchReporter::kindStats (const std::vector<VolumeStat> &stats) const
  {
    std::vector<KindStat> k = {
      {"data", 'd', "\033[34m", "\033[36m"}, {"index", 'i', "\033[32m", "\033[35m"},
      {"catalog", 'c', "\033[31m", "\033[91m"}, {"system", 's', "\033[31m", "\033[91m"},
      {"oos/ovf", 'o', "\033[38;5;215m", "\033[38;5;172m"}, {"temp", 't', "", ""}};
    std::vector<char> seen (static_cast<size_t> (files_.count ()), 0);
    for (const VolumeStat &st : stats)
      {
	const auto &r = st.vol->read ();
	for (DKNSECTS s = 0; s < st.vol->nSectTotal (); s++)
	  {
	    const size_t sid = static_cast<size_t> (s);
	    const int o = r.owner[sid];
	    if (o < 0 || o >= files_.count () || (st.trusted && !r.stab[sid]))
	      {
		continue;
	      }
	    const FILE_TYPE ftype = files_[o].ftype;
	    const int ki = FileTypeInfo::kindIndex (ftype);
	    KindStat &e = k[static_cast<size_t> (files_[o].systemOvf ? 3 : FileTypeInfo::objectRole (ftype) == 2 ? 4 : (ki >= 0 && ki < 4) ? ki : 5)];
	    e.reserved += st.sectorBytes ();
	    e.used += static_cast<int64_t> (r.alloc[sid]) * st.vol->ioPageSize ();
	    e.files += seen[static_cast<size_t> (o)] == 0 ? 1 : 0;
	    seen[static_cast<size_t> (o)] = 1;
	  }
      }
    k.erase (std::remove_if (k.begin (), k.end (), [] (const KindStat &e) { return e.files == 0; }), k.end ());
    return k;
  }

  /* One volume as rows of cells; "kinds" is the letter line for output without colour. */
  std::vector<BatchReporter::MapRow> BatchReporter::mapRows (const VolumeStat &st, long perPages, int width)
  {
    Volume &vol = *st.vol;
    const long totalPages = vol.totalPages ();
    const long cells = (totalPages + perPages - 1) / perPages;
    const HighlightState emptyHl;
    int prevMaj = -1, tone = 0;
    std::vector<MapRow> rows;
    vol.updateHwm ();
    for (long c = 0; c < cells; c++)
      {
	if (c % width == 0)
	  {
	    rows.emplace_back ();
	  }
	MapRow &row = rows.back ();
	const MapCell cell = CellRenderer::classify (vol, files_, opts_.residency, bufmap_, false, emptyHl,
						     c * perPages, perPages, totalPages, prevMaj, tone, true);
	row.cells++;
	if (opts_.color)
	  {
	    char cbuf[kCellStrMax];
	    CellRenderer::paint (cell, files_, emptyHl, kPaintBgReset, cbuf, sizeof (cbuf));
	    row.text += cbuf;
	  }
	else
	  {
	    row.text += CellRenderer::glyph (cell);
	    row.kinds += CellRenderer::kindLetter (cell, files_);
	  }
      }
    for (MapRow &row : rows)
      {
	row.text += opts_.color ? ansi::kReset : "";
	row.kinds.erase (row.kinds.find_last_not_of (' ') + 1);
      }
    return rows;
  }

  /* Smallest cell, doubling from "from" pages, that keeps the largest volume within -r rows. */
  long BatchReporter::cellPages (const std::vector<VolumeStat> &stats, long from, int width) const
  {
    long per = opts_.full ? 1 : from;
    while (!opts_.full && (maxTotalPages (stats) + per - 1) / per > static_cast<long> (width) * opts_.rows)
      {
	per *= 2;
      }
    return per;
  }

  std::string BatchReporter::cellSize (const std::vector<VolumeStat> &stats, long perPages) const
  {
    return opts_.full || stats.empty () ? "1 page"
	   : FormatUtil::humanBytes (static_cast<int64_t> (perPages) * stats[0].vol->ioPageSize ());
  }

  void BatchReporter::printShadeLegend (FILE *fp) const
  {
    if (opts_.color && bufmap_.isEnabled () && bufmap_.isLoaded ())
      {
	std::fprintf (fp, "  [\033[48;5;23m  \033[49m] in the buffer pool  [\033[48;5;53m  \033[49m] not yet flushed\n");
      }
    if (opts_.color && opts_.residency)
      {
	std::fprintf (fp, "  [\033[48;5;240m  \033[49m] in the OS page cache  [\033[48;5;237m  \033[49m] partly\n");
      }
  }

  /* Every volume as a framed map; returns the printed width. */
  int BatchReporter::printMaps (FILE *fp, const std::vector<VolumeStat> &stats, bool sameFmt)
  {
    const char *const dim = opts_.color ? ansi::kDim : "";
    const char *const reset = opts_.color ? ansi::kReset : "";
    bool hasTemp = false;
    for (const KindStat &k : kindStats (stats))
      {
	hasTemp = hasTemp || k.letter == 't';
      }
    int width = opts_.autoWidth ? std::max (24, opts_.width - 4) : opts_.width;
    const long perPages = cellPages (stats, 16, width);
    width = static_cast<int> (std::min<long> (width, std::max (76L, (maxTotalPages (stats) + perPages - 1) / perPages)));
    const Figures figures (stats, width - 4);

    std::fprintf (fp, "%s1 cell = %s in every volume%s\n", dim, cellSize (stats, perPages).c_str (), reset);
    /* The legend line of the interactive screen. */
    if (opts_.color)
      {
	std::fprintf (fp, "%s\n", MapText::legendLine (false, width + 4).c_str ());
      }
    else
      {
	std::fprintf (fp, "%s", MapText::legendBlock (hasTemp).c_str ());
      }
    printShadeLegend (fp);
    std::fprintf (fp, "\n");

    const Frame frame (fp, width, opts_.color);
    for (const VolumeStat &st : stats)
      {
	frame.top (volumeLabel (st) + ": " + realPath (st.vol->path ()));
	for (const MapRow &row : mapRows (st, perPages, width))
	  {
	    frame.row (row.text, row.cells);
	    if (!row.kinds.empty ())
	      {
		frame.row (row.kinds, static_cast<int> (row.kinds.size ()));
	      }
	  }
	for (const std::string &n : volumeNotes (st, sameFmt))
	  {
	    frame.row (dim + n + reset, static_cast<int> (n.size ()));
	  }
	frame.bottom ({figures.text (st)});
      }
    return width + 4;
  }

  /* Widths of the lane map, the same for every volume. */
  struct BatchReporter::LaneLayout
  {
    bool merged = false;	/* data and OOS/OVF share the line "data" where colour tells them apart */
    int nameW = 7;		/* "cat/sys" */
    int gutter = 9;
    int numW = 5;
    int unresW = 6;
    bool wide = false;		/* room for the unresv column */
    int sideW = 0;
    int width = 0;		/* cells on a line */
    int inner = 0;
    long perPages = 0;

    /* MB of a kind, right of the map: "│ alloc   resv  unresv ". */
    std::string columns (const std::string &alloc, const std::string &resv, const std::string &unres) const
    {
      char b[96];
      std::snprintf (b, sizeof (b), "%*s  %*s", numW, alloc.c_str (), numW, resv.c_str ());
      std::string out = b;
      if (wide)
	{
	  std::snprintf (b, sizeof (b), "  %*s", unresW, unres.c_str ());
	  out += b;
	}
      return out;
    }
  };

  /* One volume by lane. Each kind is a map of the whole volume: LINES of every lane, and the last one with a mark. */
  struct BatchReporter::VolumeLanes
  {
    std::vector<std::string> lines[LaneCount];
    std::vector<int> lineCells;
    int last[LaneCount];
    long sumRes[LaneCount] = {0};
    long sumUse[LaneCount] = {0};

    VolumeLanes ()
    {
      std::fill (last, last + LaneCount, -1);
    }
  };

  BatchReporter::LaneLayout BatchReporter::laneLayout (const std::vector<VolumeStat> &stats) const
  {
    LaneLayout lay;
    for (const KindStat &k : kindStats (stats))
      {
	lay.merged = lay.merged || (opts_.color && k.letter == 'o');
      }
    lay.gutter = lay.nameW + 2;
    const int64_t pageSize = stats.empty () ? 0 : stats[0].vol->ioPageSize ();
    lay.numW = static_cast<int> (std::max<size_t> (5, mb (static_cast<int64_t> (maxTotalPages (stats)) * pageSize).size ()));
    lay.unresW = std::max (6, lay.numW);
    const auto cellsWith = [&] (int side)
    {
      return opts_.autoWidth ? std::max (16, opts_.width - lay.gutter - 4 - side) : opts_.width;
    };
    /* The unresv column only where the map keeps 64 cells. */
    const int narrowW = 2 * lay.numW + 5;
    lay.wide = cellsWith (narrowW + lay.unresW + 2) >= 64;
    lay.sideW = narrowW + (lay.wide ? lay.unresW + 2 : 0);
    lay.width = cellsWith (lay.sideW);
    lay.perPages = cellPages (stats, kSectNPages, lay.width);
    lay.width = static_cast<int> (std::min<long> (lay.width,
						  std::max (16L, (maxTotalPages (stats) + lay.perPages - 1) / lay.perPages)));
    lay.inner = std::max (lay.gutter + lay.width + lay.sideW, opts_.autoWidth ? std::min (76, opts_.width - 4) : 76);
    return lay;
  }

  /* The lines of one volume, cell by cell; the tone of a lane changes where its file does. */
  BatchReporter::VolumeLanes BatchReporter::buildLanes (const VolumeStat &st, const LaneLayout &lay)
  {
    Volume &vol = *st.vol;
    const HighlightState noHl;
    const long total = vol.totalPages ();
    const long cells = (total + lay.perPages - 1) / lay.perPages;
    int prevMaj = -1, tone = 0;
    int laneFile[LaneCount], laneTone[LaneCount] = {0};
    std::fill (laneFile, laneFile + LaneCount, -1);
    VolumeLanes out;
    vol.updateHwm ();
    for (long c0 = 0; c0 < cells; c0 += lay.width)
      {
	const int n = static_cast<int> (std::min<long> (lay.width, cells - c0));
	std::string lane[LaneCount];
	for (int i = 0; i < n; i++)
	  {
	    const long p0 = (c0 + i) * lay.perPages;
	    const MapCell cell = CellRenderer::classify (vol, files_, opts_.residency, bufmap_, false, noHl, p0, lay.perPages,
							 total, prevMaj, tone, true);
	    LaneCell lc = lay.perPages < kSectNPages ? tallyPages (files_, cell, std::min (p0 + lay.perPages, total) - p0)
			  : tallySectors (files_, st, p0, std::min (p0 + lay.perPages, total));
	    for (int l = 0; l < LaneCount; l++)
	      {
		out.sumRes[l] += lc.res[l];
		out.sumUse[l] += lc.use[l];
		if (lc.file[l] >= 0 && lc.file[l] != laneFile[l])
		  {
		    laneTone[l] = laneFile[l] < 0 ? 0 : 1 - laneTone[l];
		    laneFile[l] = lc.file[l];
		  }
	      }
	    if (lay.merged)
	      {
		/* The larger of the two is drawn. */
		(lc.res[Ovf] > lc.res[Data] ? lc.res[Data] : lc.res[Ovf]) = 0;
	      }
	    bool taken = false;
	    for (int l = 0; l < LaneCount; l++)
	      {
		const char *const g = laneGlyph (lc, l, taken);
		if (g == nullptr)
		  {
		    lane[l] += ' ';
		    continue;
		  }
		taken = true;
		const int hue = l == CatSys && lc.sysOvf > lc.res[l] - lc.sysOvf ? static_cast<int> (Ovf) : l;
		const std::string mark = opts_.color ? std::string (cellBackground (cell)) + kLaneTones[hue][laneTone[l]] + g + ansi::kReset
					 : std::string (g);
		const int row = static_cast<int> (out.lineCells.size ());
		if (lay.merged && l == Ovf)
		  {
		    lane[Data].pop_back ();		/* the blank of this cell */
		    lane[Data] += mark;
		    out.last[Data] = row;
		    lane[l] += ' ';
		    continue;
		  }
		out.last[l] = row;
		lane[l] += mark;
	      }
	  }
	for (int l = 0; l < LaneCount; l++)
	  {
	    out.lines[l].push_back (lane[l]);
	  }
	out.lineCells.push_back (n);
      }
    if (lay.merged)
      {
	out.sumRes[Data] += out.sumRes[Ovf];
	out.sumUse[Data] += out.sumUse[Ovf];
      }
    if (lay.wide && st.trusted && out.sumRes[Unreserved] > 0 && out.last[Unreserved] < 0)
      {
	out.last[Unreserved] = 0;	/* every such sector shares its cell: no mark, but the figure */
      }
    return out;
  }

  /* The name of lane L with the blanks up to the map; only the first line of a lane has one. */
  std::string BatchReporter::laneName (int l, bool first, const LaneLayout &lay) const
  {
    const char *const dim = opts_.color ? ansi::kDim : "";
    const char *const reset = opts_.color ? ansi::kReset : "";
    const bool kind = l != Meta && l < Unknown;
    const std::string plain = first ? kLaneNames[l] : "";
    return std::string (opts_.color && kind ? kLaneTones[l][0] : dim) + plain + reset + std::string (static_cast<size_t> (lay.nameW + 1) - plain.size (), ' ');
  }

  /* The rows of one volume's frame, each LAY.inner columns wide. */
  std::vector<std::string> BatchReporter::laneRows (const VolumeStat &st, const LaneLayout &lay, const VolumeLanes &v) const
  {
    std::vector<std::string> out;
    const char *const dim = opts_.color ? ansi::kDim : "";
    const char *const reset = opts_.color ? ansi::kReset : "";
    const char *const edge = opts_.color ? "\033[38;5;240m" : "";
    const Volume &vol = *st.vol;
    const auto kindMb = [&vol] (long pages)
    {
      return mb (static_cast<int64_t> (pages) * vol.ioPageSize ());
    };
    /* Unreserved lines at the end of the volume are told as a range; -m and -B shade them, so not then. */
    int tail = *std::max_element (v.last, v.last + Unreserved) + 1;
    if (opts_.residency || (bufmap_.isEnabled () && bufmap_.isLoaded ()) || v.last[Unreserved] - tail < 1)
      {
	tail = v.last[Unreserved] + 1;
      }
    for (int l = 0; l < LaneCount; l++)
      {
	for (int k = 0; k <= v.last[l]; k++)
	  {
	    const bool rest = l == Unreserved && k == tail;
	    std::string range = rest ? mbRange (vol, k * static_cast<long> (lay.width) * lay.perPages, vol.totalPages ()) : "";
	    range.resize (std::min (range.size (), static_cast<size_t> (std::max (0, lay.inner - lay.gutter - lay.sideW))));
	    const int n = rest ? static_cast<int> (range.size ()) : v.lineCells[k];
	    const std::string side = k > 0 ? lay.columns ("", "", "")
				     : l == Unreserved ? lay.columns ("", "", kindMb (v.sumRes[l]))
				     : lay.columns (kindMb (v.sumUse[l]), st.trusted ? kindMb (v.sumRes[l]) : "?", "");
	    out.push_back (laneName (l, k == 0, lay) + edge + "│" + reset
			   + (rest ? dim + range + reset : v.lines[l][k])
			   + std::string (static_cast<size_t> (std::max (0, lay.inner - lay.gutter - lay.sideW - n)), ' ') + edge
			   + "│" + reset + " " + side + " ");
	    if (rest)
	      {
		break;
	      }
	  }
      }
    return out;
  }

  /* Every volume with one line per kind, in the column order of the kind table; returns the width of the table. */
  int BatchReporter::printLanes (FILE *fp, const std::vector<VolumeStat> &stats, bool sameFmt)
  {
    const char *const dim = opts_.color ? ansi::kDim : "";
    const char *const reset = opts_.color ? ansi::kReset : "";
    const LaneLayout lay = laneLayout (stats);
    const Frame frame (fp, lay.inner, opts_.color);

    const std::string head = lay.columns ("alloc", "resv", "unresv");
    /* The file size stands beside the column names, or below when a path leaves no room. */
    bool sizeOnTop = true;
    for (const VolumeStat &st : stats)
      {
	sizeOnTop = sizeOnTop && frame.fits (volumeLabel (st) + ": " + realPath (st.vol->path ()), {mb (st.sizeBytes ()) + " MB", head});
      }
    std::fprintf (fp, "%s1 cell = %s in every volume, figures in MB%s\n", dim,
		  cellSize (stats, lay.perPages).c_str (), reset);
    std::fprintf (fp, "%s\n", opts_.color ? MapText::legendLine (false, lay.inner + 4, true).c_str ()
		  : "[⠿⠾⠶⠴⠤] 100..20% allocated  [⠂] empty  [#] metadata  [?] unknown");
    printShadeLegend (fp);
    std::fprintf (fp, "\n");

    for (const VolumeStat &st : stats)
      {
	const std::string size = mb (st.sizeBytes ()) + " MB";
	std::fprintf (fp, "%s", &st == &stats.front () ? "" : "\n");
	frame.top (volumeLabel (st) + ": " + realPath (st.vol->path ()),
		   sizeOnTop ? std::vector<std::string> {size, head} : std::vector<std::string> {head});
	for (const std::string &n : volumeNotes (st, sameFmt))
	  {
	    frame.row (dim + n + reset, static_cast<int> (n.size ()));
	  }
	for (const std::string &row : laneRows (st, lay, buildLanes (st, lay)))
	  {
	    frame.row (row, lay.inner);
	  }
	/* Reserved is what the sector table says, as in the table below. */
	const int64_t unreserved = st.unreserved * st.sectorBytes ();
	std::vector<std::string> sums {lay.columns (mb (st.allocBytes ()), st.trusted ? mb (st.sizeBytes () - unreserved) : "?",
						    st.trusted ? mb (unreserved) : "?")};
	if (!sizeOnTop)
	  {
	    sums.insert (sums.begin (), "total " + size);
	  }
	frame.bottom (sums);
      }
    return lay.inner + 4;
  }

  /* Reserved space of every volume by kind, and per kind over all volumes. */
  struct BatchReporter::KindTable
  {
    std::vector<KindColumn> cols;
    std::vector<int64_t> rowSum;	/* reserved, by volume */
    int64_t reserved = 0;		/* volumes with a usable sector table only, as ALLSIZE */
    int64_t allSize = 0;
  };

  BatchReporter::KindTable BatchReporter::collectKinds (const std::vector<VolumeStat> &stats) const
  {
    KindTable t;
    static const char *const defs[][2] = {{"meta", "#"}, {"cat/sys", "cs"}, {"data", "d"}, {"oos/ovf", "o"},
      {"index", "i"}, {"temp", "t"}, {"unknown", "?"}};
    for (const auto &d : defs)
      {
	KindColumn c;
	c.head = d[0];
	c.letters = d[1];
	t.cols.push_back (c);
      }
    for (const VolumeStat &st : stats)
      {
	t.allSize += st.trusted ? st.sizeBytes () : 0;
	for (KindColumn &c : t.cols)
	  {
	    c.reserved.push_back (0);
	    c.allocated.push_back (0);
	  }
	for (const KindStat &k : kindStats ({st}))
	  {
	    addToColumns (t.cols, k.letter, k.reserved, k.used, st.trusted);
	  }
	addToColumns (t.cols, '#', st.trusted ? st.meta * st.sectorBytes () : 0, 0, st.trusted);
	addToColumns (t.cols, '?', (st.unknown + (st.trusted ? 0 : st.meta)) * st.sectorBytes (), 0, st.trusted);
	int64_t sum = 0;
	for (const KindColumn &c : t.cols)
	  {
	    sum += c.reserved.back ();
	  }
	t.rowSum.push_back (sum);
	t.reserved += st.trusted ? sum : 0;
      }
    /* A file can span volumes, so files are counted once over all of them. */
    for (const KindStat &k : kindStats (stats))
      {
	for (KindColumn &c : t.cols)
	  {
	    if (c.letters.find (k.letter) != std::string::npos)
	      {
		c.files += k.files;
		/* --simple has no fixed colour for temporary files, so no sample. */
		const bool temp = k.letter == 't';
		c.tones = temp && opts_.simple ? ""
			  : std::string (temp ? "\033[33m" : k.tone1) + "⠿" + (temp ? "\033[93m" : k.tone2) + "⠿" + ansi::kReset;
	      }
	  }
      }
    t.cols.erase (std::remove_if (t.cols.begin (), t.cols.end (), [] (const KindColumn &c) { return !c.any; }), t.cols.end ());
    return t;
  }

  /* Reserved and allocated space of every volume by kind, under either map. */
  void BatchReporter::printKindTable (FILE *fp, const std::vector<VolumeStat> &stats, int tableWidth) const
  {
    const char *const bold = opts_.color ? ansi::kBold : "";
    const char *const reset = opts_.color ? ansi::kReset : "";
    const char *const edge = opts_.color ? "\033[38;5;240m" : "";
    const KindTable t = collectKinds (stats);
    const std::vector<KindColumn> &cols = t.cols;

    /* rows[0] and rows[1] are the heading; every row has a label, one cell per column, reserved and size. */
    TableRows rows = {{"MB"}, {"files"}};
    for (const KindColumn &c : cols)
      {
	rows[0].push_back (c.head);
	rows[1].push_back (c.files > 0 ? std::to_string (c.files) : "");
      }
    rows[0].insert (rows[0].end (), {"reserved", "size"});
    rows[1].insert (rows[1].end (), {"", ""});
    for (size_t v = 0; v < stats.size (); v++)
      {
	addPair (rows, cols, volumeLabel (stats[v]),
		 stats[v].trusted ? valueShare (t.rowSum[v], stats[v].sizeBytes ()) : "?", stats[v].sizeBytes (),
		 stats[v].trusted, [v] (const KindColumn &c) { return c.reserved[v]; },
		 [v] (const KindColumn &c) { return c.allocated[v]; });
      }
    const size_t totalRow = rows.size ();
    if (t.allSize > 0)	/* no usable sector table at all: nothing was added up */
      {
	addPair (rows, cols, "total", valueShare (t.reserved, t.allSize), t.allSize, true,
		 [] (const KindColumn &c) { return c.sum; }, [] (const KindColumn &c) { return c.used; });
      }
    alignShares (rows);

    const size_t tableW = static_cast<size_t> (tableWidth);
    const ColumnFit fit = fitColumns (rows, cols, tableW);
    const std::vector<size_t> &w = fit.w;
    const std::vector<size_t> &gap = fit.gap;
    std::string rule;
    for (size_t i = 0; i < std::max (tableW, fit.need); i++)
      {
	rule += "─";
      }
    const bool samples = opts_.color && samplesFit (cols, fit);
    std::fprintf (fp, "\n");
    for (size_t n = 0; n < rows.size (); n++)
      {
	const bool isTotal = n == totalRow;
	if (n == 2 || isTotal)
	  {
	    std::fprintf (fp, "%s%s%s\n", edge, rule.c_str (), reset);
	  }
	std::fprintf (fp, "%s%*s%-*s", n == 0 || isTotal ? bold : "", static_cast<int> (gap[0]), "", static_cast<int> (w[0]), rows[n][0].c_str ());
	for (size_t i = 1; i < w.size (); i++)
	  {
	    const std::string &cell = rows[n][i];
	    const bool sample = n == 0 && samples && i <= cols.size () && !cols[i - 1].tones.empty ();
	    std::fprintf (fp, "%*s", static_cast<int> (gap[i] + w[i] - cell.size () - (sample ? 3 : 0)), "");
	    std::fprintf (fp, "%s%s%s%s", sample ? cols[i - 1].tones.c_str () : "", sample ? " " : "", sample ? bold : "",
			  cell.c_str ());
	  }
	std::fprintf (fp, "%s\n", reset);
      }
    std::fprintf (fp, "\n");
  }

  DiagnosticReport BatchReporter::emit (FILE *fp)
  {
    const char *const bold = opts_.color ? ansi::kBold : "";
    const char *const reset = opts_.color ? ansi::kReset : "";

    const time_t now = std::time (nullptr);
    struct tm tmv;
    char ts[40] = "";
    if (localtime_r (&now, &tmv) != nullptr)
      {
	std::strftime (ts, sizeof (ts), "%Y-%m-%d %H:%M:%S %z", &tmv);
      }

    inspector_.markSystemOverflows ();
    std::vector<VolumeStat> stats;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	Volume &vol = vols_.at (vi);
	if (!opts_.volFilter.isSelected (vol.volId ()))
	  {
	    continue;
	  }
	VolumeStat st;
	st.vol = &vol;
	st.trusted = !vol.stabOutOfRange ();
	const auto &r = vol.read ();
	for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	  {
	    const size_t sid = static_cast<size_t> (s);
	    st.allocPages += r.alloc[sid];
	    if (!r.stab[sid])
	      {
		st.unreserved++;
	      }
	    else if (r.owner[sid] < 0 && vol.isSystemSector (s))
	      {
		st.meta++;
	      }
	    else if (r.owner[sid] < 0)
	      {
		st.unknown++;
	      }
	    if (sid < r.ownerUnverified.size () && r.ownerUnverified[sid] != 0)
	      {
		st.unverified++;
	      }
	  }
	stats.push_back (st);
      }

    bool sameFmt = !vols_.hasUnsupportedStorageFormatSelected (opts_.volFilter);
    for (const VolumeStat &st : stats)
      {
	sameFmt = sameFmt && st.vol->storageFormat () == stats[0].vol->storageFormat ();
      }
    std::string fmtInfo;
    if (sameFmt && !stats.empty () && stats[0].vol->storageFormat () != 0)
      {
	fmtInfo = ", storage format " + std::to_string (static_cast<int> (stats[0].vol->storageFormat ()));
      }

    const std::string &rel = vols_.logInfo ().release;
    std::fprintf (fp, "\n%sCUBRID VOLUME MAP%s  %s, %s\n\n", bold, reset, OptionParser::toolVersion (), ts);
    std::fprintf (fp, "  instance: %s, release %s, volumes %d, files %d%s\n",
		  opts_.dbName.empty () ? "?" : opts_.dbName.c_str (), rel.empty () ? "unknown" : rel.c_str (),
		  vols_.count (), files_.activeCount (), fmtInfo.c_str ());
    io_.finishBatchWindow (proc_.snapshot ().serverPid);
    printEnvironment (fp);
    printShutdown (fp);
    if (vols_.hasUnsupportedSelected (opts_.volFilter))
      {
	std::fprintf (fp, "  warning: %s\n", vols_.unsupportedBannerSelected (opts_.volFilter).c_str ());
      }
    if (vols_.hasUnsupportedStorageFormatSelected (opts_.volFilter))
      {
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    const Volume &v = vols_.at (vi);
	    if (opts_.volFilter.isSelected (v.volId ()) && v.isUnsupportedStorageFormat ())
	      {
		std::fprintf (fp,
			      "  warning: vol %d has unsupported storage format %d - shown using format %d layout,"
			      " values may be wrong\n",
			      static_cast<int> (v.volId ()), static_cast<int> (v.storageFormat ()),
			      kMaxSupportedStorageFormat);
	      }
	  }
      }
    for (const auto &cn : vols_.chainNotes ())
      {
	std::fprintf (fp, "  %s\n", cn.c_str ());
      }
    printDiscovery (fp);
    if (bufmap_.hasPath ())
      {
	std::fprintf (fp, "  bufmap: %s\n", bufmap_.summary ().c_str ());
      }
    std::fprintf (fp, "\n");

    if (!stats.empty ())
      {
	const int mapWidth = opts_.simple ? printMaps (fp, stats, sameFmt) : printLanes (fp, stats, sameFmt);
	printKindTable (fp, stats, mapWidth);
      }
    printSkipped (fp);

    DiagnosticReport report;
    if (opts_.check || opts_.warnIdlePct > 0)
      {
	const auto unres = discovery_.unreservedSectorsSnapshot ();
	report = DiagnosticsEngine::evaluate (opts_, vols_, files_, bufmap_, inspector_, discovery_.sweepLeft (),
					      discovery_.dupSectorClaims (), discovery_.firstDupVol (),
					      discovery_.firstDupSect (), &unres);
	DiagnosticsEngine::noteRunningServer (report, proc_.serverStateName ());
	printFindings (fp, report);
      }
    return report;
  }
} // namespace cub_volmap
