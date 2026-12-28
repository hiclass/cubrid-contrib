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

#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace cub_volmap
{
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
	std::fprintf (fp, "  log: release %s, shut down cleanly\n", lg.release.c_str ());
      }
    else if (lg.shutdownState == 0)
      {
	/* An open log is normal while a server runs; the server line says so. */
	const char *why = proc_.snapshot ().serverPid > 0 ? ""
			  : (std::strcmp (proc_.serverStateName (), "unknown") == 0)
			    ? ", not shut down cleanly (or a server is still running)"
			    : ", not shut down cleanly (restart recovery needed)";
	std::fprintf (fp, "  log: release %s%s\n", lg.release.c_str (), why);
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
    std::fprintf (fp, "  server: %s\n", st.c_str ());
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
		  opts_.plain ? "" : ansi::kBold, opts_.plain ? "" : ansi::kReset, n);
    for (const auto &sk : vols_.skipped ())
      {
	if (!opts_.volFilter.isSelected (sk.listedVolId))
	  {
	    continue;
	  }
	if (sk.listedVolId < 0)
	  {
	    std::fprintf (fp, "  [temp dir] %s: %s\n", sk.path.c_str (), sk.reason.c_str ());
	    continue;
	  }
	std::fprintf (fp, "  [vol %d] %s: %s%s\n", sk.listedVolId, sk.path.c_str (), sk.reason.c_str (),
		      sk.cause == SkipCause::Damaged ? " (damaged header)" : "");
      }
    std::fprintf (fp, "\n");
  }

  void BatchReporter::printFindings (FILE *fp, const DiagnosticReport &report) const
  {
    std::fprintf (fp, "%sFINDINGS%s\n", opts_.plain ? "" : ansi::kBold, opts_.plain ? "" : ansi::kReset);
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
	std::fprintf (fp, "%s\n",
		      (vols_.hasUnsupportedSelected (opts_.volFilter)
		       || vols_.hasUnsupportedStorageFormatSelected (opts_.volFilter))
			? "  no findings (unsupported volume version or storage format - integrity checks skipped)"
			: (hasSweepSkipped ? "  no findings (some sectors were not probed; rerun with --full-sweep)"
					   : "  no findings - ownership fully attributed, no skew"));
      }
    std::fprintf (fp, "\n");
  }

  DiagnosticReport BatchReporter::emit (FILE *fp)
  {
    int64_t totalBytes = 0, totalReservedPages = 0, totalAllocPages = 0;
    int untrustedStabVols = 0;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &v = vols_.at (vi);
	totalBytes += static_cast<int64_t> (v.nSectTotal ()) * kSectNPages * v.ioPageSize ();
	if (v.stabOutOfRange ())
	  {
	    untrustedStabVols++;
	  }
      }
    if (untrustedStabVols == 0)
      {
	for (int i = 0; i < files_.count (); i++)
	  {
	    totalReservedPages += static_cast<int64_t> (files_[i].nSectorTotal) * kSectNPages;
	    totalAllocPages += files_[i].allocPages;
	  }
      }
    else
      {
	for (int i = 0; i < files_.count (); i++)
	  {
	    for (const auto &sr : files_[i].sects)
	      {
		const Volume *sv = vols_.findByVolId (sr.volid);
		if (sv != nullptr && !sv->stabOutOfRange ())
		  {
		    totalReservedPages += kSectNPages;
		    totalAllocPages += __builtin_popcountll (sr.bitmap);
		  }
	      }
	  }
      }

    const time_t now = std::time (nullptr);
    struct tm tmv;
    char ts[32] = "";
    if (localtime_r (&now, &tmv) != nullptr)
      {
	std::strftime (ts, sizeof (ts), "%Y-%m-%d %H:%M:%S", &tmv);
      }

    /* One format for all volumes goes in the summary; otherwise each volume shows its own. */
    bool sameFmt = !vols_.hasUnsupportedStorageFormatSelected (opts_.volFilter);
    for (int vi = 1; vi < vols_.count (); vi++)
      {
	sameFmt = sameFmt && vols_.at (vi).storageFormat () == vols_.at (0).storageFormat ();
      }
    std::string fmtInfo;
    if (sameFmt && vols_.count () > 0 && vols_.at (0).storageFormat () > 0)
      {
	fmtInfo = ", storage format " + std::to_string (static_cast<int> (vols_.at (0).storageFormat ()));
      }

    std::fprintf (fp, "\n%sCUBRID VOLUME MAP%s  db %s  %s\n\n  volumes %d, files %d, total %s%s\n",
		  opts_.plain ? "" : ansi::kBold, opts_.plain ? "" : ansi::kReset,
		  opts_.dbName.empty () ? "?" : opts_.dbName.c_str (), ts,
		  vols_.count (), files_.activeCount (), FormatUtil::humanBytes (totalBytes).c_str (), fmtInfo.c_str ());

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
    io_.finishBatchWindow (proc_.snapshot ().serverPid);
    printEnvironment (fp);
    printDiscovery (fp);

    if (untrustedStabVols > 0 && untrustedStabVols == vols_.count ())
      {
	int64_t allVolAlloc = 0;
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    const Volume &v = vols_.at (vi);
	    const auto &vr = v.read ();
	    for (DKNSECTS s = 0; s < v.nSectTotal (); s++)
	      {
		allVolAlloc += vr.alloc[static_cast<size_t> (s)];
	      }
	  }
	std::fprintf (fp, "  pages unknown reserved / %lld allocated  (sector table untrusted on all %d volume(s))\n",
		      static_cast<long long> (allVolAlloc), untrustedStabVols);
      }
    else if (totalReservedPages > 0)
      {
	const int64_t idlep = (totalReservedPages - totalAllocPages > 0) ? (totalReservedPages - totalAllocPages) : 0;
	const int psz = (vols_.count () > 0) ? vols_.at (0).ioPageSize () : 16384;
	const double ip = 100.0 * static_cast<double> (idlep) / static_cast<double> (totalReservedPages);
	char exclNote[80] = "";
	if (untrustedStabVols > 0)
	  {
	    std::snprintf (exclNote, sizeof (exclNote), "  [excludes %d volume(s) with untrusted sector table]",
			   untrustedStabVols);
	  }
	std::fprintf (fp, "  pages %lld reserved / %lld allocated  (idle %s = %.2f%%)%s\n",
		      static_cast<long long> (totalReservedPages), static_cast<long long> (totalAllocPages),
		      FormatUtil::humanBytes (idlep * psz).c_str (), ip,
		      exclNote);
      }
    std::fprintf (fp, "\n");

    /* Legend: samples are bracketed, since single braille dots look like blanks. */
    if (opts_.plain)
      {
	std::fprintf (fp,
		      "LEGEND\n"
		      "  data [@ 0 8]   index [/ \\ X]   catalog [+ = *]   system [$]   temp [~]\n"
		      "  [_] reserved, nothing allocated   [.] not reserved   [#] volume metadata   [?] unknown owner\n\n\n");
      }
    else
      {
	std::fprintf (fp,
		      "%sLEGEND%s\n"
		      "  kind    [\033[34m\xe2\xa0\xbf\xe2\xa0\xbf\033[36m\xe2\xa0\xbf\xe2\xa0\xbf\033[0m] data   [\033[32m\xe2\xa0\xbf\xe2\xa0\xbf\033[35m\xe2\xa0\xbf\xe2\xa0\xbf\033[0m] index   [\033[31m\xe2\xa0\xbf\xe2\xa0\xbf\033[91m\xe2\xa0\xbf\xe2\xa0\xbf\033[0m] catalog/system   [\033[38;5;215m\xe2\xa0\xbf\xe2\xa0\xbf\033[38;5;172m\xe2\xa0\xbf\xe2\xa0\xbf\033[0m] oos/ovf   temp: one color per file\n"
		      "          the two tones alternate at every file change\n\n"
		      "  fill    [\xe2\xa0\xbf\xe2\xa0\xbf\xe2\xa0\xbf] 100%%   [\xe2\xa0\xbe\xe2\xa0\xbe\xe2\xa0\xbe] 80%%   [\xe2\xa0\xb6\xe2\xa0\xb6\xe2\xa0\xb6] 60%%   [\xe2\xa0\xb4\xe2\xa0\xb4\xe2\xa0\xb4] 40%%   [\xe2\xa0\xa4\xe2\xa0\xa4\xe2\xa0\xa4] 20%% or less\n"
		      "          pages allocated in the cell\n\n"
		      "  empty   [\033[38;5;208m\xe2\xa0\x82\xe2\xa0\x82\xe2\xa0\x82\033[0m] reserved, nothing allocated   [\033[38;5;242m\xe2\xa0\x82\xe2\xa0\x82\xe2\xa0\x82\033[0m] not reserved\n"
		      "  other   [\033[38;5;238m#\033[0m] volume metadata   [?] unknown owner\n\n\n",
		      ansi::kBold, ansi::kReset);
      }

    if (bufmap_.hasPath ())
      {
	const std::string bsum = bufmap_.summary ();
	if (opts_.plain)
	  {
	    std::fprintf (fp,
			  "BUFMAP  %s\n        (per-volume 'buf N pages (unflushed M)' = pages of that volume in cub_server's buffer pool; unflushed = DIRTY or FLUSHING)\n\n",
			  bsum.c_str ());
	  }
	else
	  {
	    std::fprintf (fp,
			  "%sBUFMAP%s  %s\n        background \033[48;5;23m teal \033[49m = cell has buffered pages   "
			  "\033[48;5;53m purple \033[49m = cell has unflushed buffered pages, DIRTY or FLUSHING (memory newer than volume)\n\n",
			  ansi::kBold, ansi::kReset, bsum.c_str ());
	  }
      }

    const HighlightState emptyHl;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	Volume &vol = vols_.at (vi);
	if (!opts_.volFilter.isSelected (vol.volId ()))
	  {
	    continue;
	  }
	const auto &r = vol.read ();
	long res = 0, switches = 0, unknown2 = 0, unverifiedOwners = 0;
	int64_t alloc = 0;
	for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	  {
	    const size_t sid = static_cast<size_t> (s);
	    res += r.stab[sid];
	    alloc += r.alloc[sid];
	    if (r.stab[sid] && r.owner[sid] < 0 && !vol.isSystemSector (s))
	      {
		unknown2++;
	      }
	    if (sid < r.ownerUnverified.size () && r.ownerUnverified[sid] != 0)
	      {
		unverifiedOwners++;
	      }
	    if (s > 0 && r.owner[sid] >= 0 && r.owner[sid - 1] >= 0 && r.owner[sid] != r.owner[sid - 1])
	      {
		switches++;
	      }
	  }

	const long totalPages = vol.totalPages ();
	long cells = static_cast<long> (opts_.width) * opts_.rows;
	long perPages = opts_.full
			  ? 1
			  : (((totalPages + cells - 1) / cells + kSectNPages - 1) / kSectNPages) * kSectNPages;
	if (perPages < 1)
	  {
	    perPages = 1;
	  }
	if (opts_.full)
	  {
	    cells = totalPages;
	  }

	/* Count map-visible switches. */
	long visibleSwitches = 0;
	{
	  int pm = -1, dpm = -1, dtn = 0;
	  for (long c2 = 0; c2 < cells; c2++)
	    {
	      const MapCell cl = CellRenderer::classify (vol, files_, opts_.residency, bufmap_, false, emptyHl,
							 c2 * perPages, perPages, totalPages, dpm, dtn, false);
	      if (cl.state == ' ')
		{
		  break;
		}
	      if (cl.maj >= 0)
		{
		  if (pm >= 0 && cl.maj != pm)
		    {
		      visibleSwitches++;
		    }
		  pm = cl.maj;
		}
	    }
	}

	std::string resinfo;
	if (!sameFmt)
	  {
	    resinfo += "  storage format " + std::to_string (static_cast<int> (vol.storageFormat ()));
	  }
	if (opts_.residency && vol.residency ().available ())
	  {
	    const int sub = vol.ioPageSize () / 4096;
	    char rb[64];
	    std::snprintf (rb, sizeof (rb), "  resident %.1f%%",
			   totalPages > 0 ? 100.0 * static_cast<double> (vol.residency ().resTotal)
					      / (static_cast<double> (totalPages) * sub)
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
	    if (bm.freed > 0)
	      {
		std::snprintf (fr, sizeof (fr), ", freed %ld", bm.freed);
	      }
	    std::snprintf (bb, sizeof (bb), "  buf %ld pages (unflushed %ld%s%s)", bm.total, bm.dirty, fl, fr);
	    resinfo += bb;
	  }

	char absBuf[PATH_MAX];
	const std::string absPath = (realpath (vol.path ().c_str (), absBuf) != nullptr) ? absBuf : vol.path ();
	const char *const dim = opts_.plain ? "" : ansi::kDim;
	const char *const reset = opts_.plain ? "" : ansi::kReset;
	std::fprintf (fp, "%s[vol %d] %s%s\n", opts_.plain ? "" : ansi::kBold, static_cast<int> (vol.volId ()),
		      absPath.c_str (), reset);
	if (vol.stabOutOfRange ())
	  {
	    std::fprintf (fp, "  %s   sectors unknown/%d reserved (sector table untrusted)   cell = %ld pages (%s)\n",
			  FormatUtil::humanBytes (static_cast<int64_t> (totalPages) * vol.ioPageSize ()).c_str (),
			  vol.nSectTotal (), perPages,
			  FormatUtil::humanBytes (static_cast<int64_t> (perPages) * vol.ioPageSize ()).c_str ());

	    char mapinfo[40] = "";
	    if (switches > visibleSwitches)
	      {
		std::snprintf (mapinfo, sizeof (mapinfo), " (map shows %ld)", visibleSwitches);
	      }
	    char uvinfo[40] = "";
	    if (unverifiedOwners > 0)
	      {
		std::snprintf (uvinfo, sizeof (uvinfo), ", unverified %ld", unverifiedOwners);
	      }
	    std::fprintf (fp,
			  "%s  pages unknown reserved / %lld allocated (idle unknown)   owner switches %ld%s   unknown n/a%s%s\n",
			  opts_.plain ? "" : ansi::kDim, static_cast<long long> (alloc), switches, mapinfo, uvinfo,
			  opts_.plain ? "" : ansi::kReset);
	  }
	else
	  {
	    std::fprintf (fp, "  %s   sectors %ld/%d reserved   cell = %ld pages (%s)\n",
			  FormatUtil::humanBytes (static_cast<int64_t> (totalPages) * vol.ioPageSize ()).c_str (),
			  res, vol.nSectTotal (), perPages,
			  FormatUtil::humanBytes (static_cast<int64_t> (perPages) * vol.ioPageSize ()).c_str ());

	    const int64_t idlep = static_cast<int64_t> (res) * kSectNPages - alloc;
	    char mapinfo[40] = "";
	    if (switches > visibleSwitches)
	      {
		std::snprintf (mapinfo, sizeof (mapinfo), " (map shows %ld)", visibleSwitches);
	      }
	    char uvinfo[40] = "";
	    if (unverifiedOwners > 0)
	      {
		std::snprintf (uvinfo, sizeof (uvinfo), ", unverified %ld", unverifiedOwners);
	      }
	    std::fprintf (fp, "%s  pages %lld reserved / %lld allocated (idle %s)   owner switches %ld%s   unknown %ld%s%s\n",
			  opts_.plain ? "" : ansi::kDim, static_cast<long long> (res) * kSectNPages,
			  static_cast<long long> (alloc),
			  FormatUtil::humanBytes ((idlep > 0 ? idlep : 0) * vol.ioPageSize ()).c_str (),
			  switches, mapinfo, unknown2, uvinfo, opts_.plain ? "" : ansi::kReset);
	  }

	if (!resinfo.empty ())
	  {
	    std::fprintf (fp, "%s%s%s\n", dim, resinfo.c_str (), reset);
	  }

	if (switches > 100 && visibleSwitches * 10 < switches)
	  {
	    std::fprintf (fp,
			  "%s  fragmentation detail mostly hidden by cell zoom - use -f or --check for per-page view%s\n",
			  opts_.plain ? "" : ansi::kDim, opts_.plain ? "" : ansi::kReset);
	  }

	const auto &ds = vol.deep ();
	if (opts_.deep && ds.dataPages == 0 && ds.tdeSkipped > 0)
	  {
	    std::fprintf (fp, "%s  deep: no readable data pages - %lld TDE pages excluded (not decrypted)%s\n",
			  opts_.plain ? "" : ansi::kDim, static_cast<long long> (ds.tdeSkipped),
			  opts_.plain ? "" : ansi::kReset);
	  }
	if (opts_.deep && ds.dataPages > 0)
	  {
	    char tde[64] = "";
	    if (ds.tdeSkipped > 0)
	      {
		std::snprintf (tde, sizeof (tde), ", %lld TDE pages excluded (not decrypted)",
			       static_cast<long long> (ds.tdeSkipped));
	      }
	    char skipped[96] = "";
	    if (ds.idMismatch > 0 || ds.readFailSects > 0)
	      {
		std::snprintf (skipped, sizeof (skipped), ", skipped: id mismatch %lld pages, read failed %lld sectors",
			       static_cast<long long> (ds.idMismatch), static_cast<long long> (ds.readFailSects));
	      }
	    std::fprintf (fp,
			  "%s  deep: data pages %lld, records %lld, in-page free %s of %s, forwarding %.2f%%%s%s"
			  "  (page cache returned %s, kept %s pre-warm)%s\n",
			  opts_.plain ? "" : ansi::kDim, static_cast<long long> (ds.dataPages),
			  static_cast<long long> (ds.recs),
			  FormatUtil::humanBytes (ds.freeBytes).c_str (),
			  FormatUtil::humanBytes (ds.dataPages * vol.userSize ()).c_str (),
			  ds.slots > 0 ? 100.0 * static_cast<double> (ds.fwdSlots) / static_cast<double> (ds.slots) : 0.0,
			  tde, skipped, FormatUtil::humanBytes (ds.cacheReturned).c_str (),
			  FormatUtil::humanBytes (ds.cacheKept).c_str (), opts_.plain ? "" : ansi::kReset);
	  }

	std::fprintf (fp, "\n");
	int prevMaj = -1, tone = 0;
	vol.updateHwm ();
	for (long c = 0; c < cells; c++)
	  {
	    const long p0 = c * perPages;
	    if (p0 >= totalPages)
	      {
		break;
	      }
	    if (c % opts_.width == 0)
	      {
		if (c > 0)
		  {
		    std::fprintf (fp, "%s\n", opts_.plain ? "" : ansi::kReset);
		  }
	      }
	    const MapCell cell = CellRenderer::classify (vol, files_, opts_.residency, bufmap_, false, emptyHl,
							 p0, perPages, totalPages, prevMaj, tone, true);
	    char cbuf[kCellStrMax];
	    CellRenderer::paint (cell, files_, emptyHl, opts_.plain, kPaintBgReset, cbuf, sizeof (cbuf));
	    std::fputs (cbuf, fp);
	  }
	std::fprintf (fp, "%s\n\n\n", opts_.plain ? "" : ansi::kReset);
      }

    /* BY KIND summary */
    static const char *const kKinds[5] = {"DATA", "INDEX", "CATALOG", "SYSTEM", "ETC(temp)"};
    std::fprintf (fp, "%sBY KIND%s\n", opts_.plain ? "" : ansi::kBold, opts_.plain ? "" : ansi::kReset);
    const int psz = (vols_.count () > 0) ? vols_.at (0).ioPageSize () : 16384;
    for (int ki = 0; ki < 5; ki++)
      {
	int cnt = 0;
	int64_t resPages = 0, allocPages = 0;
	for (int i = 0; i < files_.count (); i++)
	  {
	    if (files_[i].nSectorTotal == 0 && files_[i].sectorsSeen == 0)
	      {
		continue;
	      }
	    if (FileTypeInfo::kindIndex (files_[i].ftype) == ki)
	      {
		cnt++;
		resPages += static_cast<int64_t> (files_[i].nSectorTotal) * kSectNPages;
		allocPages += files_[i].allocPages;
	      }
	  }
	if (cnt == 0)
	  {
	    continue;
	  }
	const int64_t idle = (resPages - allocPages > 0) ? (resPages - allocPages) : 0;
	std::fprintf (fp, "  %-9s files %5d  reserved %9s  allocated %9s  idle %8s (%5.1f%%)\n",
		      kKinds[ki], cnt, FormatUtil::humanBytes (resPages * psz).c_str (),
		      FormatUtil::humanBytes (allocPages * psz).c_str (),
		      FormatUtil::humanBytes (idle * psz).c_str (),
		      resPages > 0 ? (100.0 * static_cast<double> (idle) / static_cast<double> (resPages)) : 0.0);
      }
    std::fprintf (fp, "\n");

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
