#include "analysis/DiagnosticsEngine.hpp"
#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define CHECK(cond)                                                                                       \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO_M2 CHECK FAILED at line %d: %s\n", __LINE__, #cond);              \
	  std::exit (1);                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  constexpr int kPgSz = 16384;

  struct SectSpec
  {
    INT16 volid;
    DKNSECTS sectid;
    uint64_t bitmap;
  };

  void writeVol (const std::string &path, INT16 volid, DKNSECTS nsect, uint64_t stabMask,
		 INT32 storageFormat = 1, bool badStab = false)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    CHECK (fd >= 0);
    CHECK (::ftruncate (fd, static_cast<off_t> (nsect) * kSectNPages * kPgSz) == 0);

    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (page.data () + prv);
    std::memset (vhdr, 0, sizeof (*vhdr));
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = kPgSz;
    vhdr->volid = volid;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = nsect;
    vhdr->stab_npages = badStab ? 0 : 1;
    vhdr->stab_first_page = 1;
    vhdr->sys_lastpage = 1;
    vhdr->storage_format = storageFormat;
    vhdr->boot_hfid = {{-1, -1}, -1};
    CHECK (::pwrite (fd, page.data (), kPgSz, 0) == kPgSz);

    std::memset (page.data (), 0, kPgSz);
    auto *pr1 = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr1->pageid = 1;
    pr1->volid = volid;
    pr1->ptype = PAGE_VOLBITMAP;
    std::memcpy (page.data () + prv, &stabMask, sizeof (stabMask));
    CHECK (::pwrite (fd, page.data (), kPgSz, kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeFileHeader (const std::string &path, INT16 volid, PAGEID pageid, FILE_TYPE ftype,
			const std::vector<SectSpec> &sects, int64_t lsaPage = 10)
  {
    const int prv = userAreaOffset ();
    std::vector<char> page (kPgSz, 0);
    auto *pr = reinterpret_cast<FILEIO_PAGE_RESERVED *> (page.data ());
    pr->pageid = pageid;
    pr->volid = volid;
    pr->ptype = PAGE_FTAB;
    pr->lsa.pageid = lsaPage;
    pr->lsa.offset = 32;

    auto *fh = reinterpret_cast<FILE_HEADER *> (page.data () + prv);
    std::memset (fh, 0, sizeof (*fh));
    fh->type = ftype;
    fh->self = {pageid, volid};
    fh->time_creation = 100;
    fh->vpid_sticky_first = {-1, -1};
    fh->n_sector_total = static_cast<int> (sects.size ());
    fh->n_page_total = 4 * static_cast<int> (sects.size ());
    fh->offset_to_partial_ftab = sizeof (FILE_HEADER);
    fh->offset_to_full_ftab = -1;
    fh->offset_to_user_page_ftab = -1;

    auto *ext = reinterpret_cast<FILE_EXTENSIBLE_DATA *> (page.data () + prv + sizeof (FILE_HEADER));
    ext->max_size = static_cast<int> (sects.size ());
    ext->size_of_item = static_cast<INT16> (sizeof (FILE_PARTIAL_SECTOR));
    ext->n_items = static_cast<int> (sects.size ());
    ext->vpid_next = {-1, -1};
    const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
    auto *items = reinterpret_cast<FILE_PARTIAL_SECTOR *> (reinterpret_cast<char *> (ext) + alignedHdr);
    for (size_t i = 0; i < sects.size (); i++)
      {
	items[i].vsid = {sects[i].sectid, sects[i].volid};
	items[i].page_bitmap = sects[i].bitmap;
      }

    const int fd = ::open (path.c_str (), O_RDWR);
    CHECK (fd >= 0);
    CHECK (::pwrite (fd, page.data (), kPgSz, static_cast<off_t> (pageid) * kPgSz) == kPgSz);
    ::close (fd);
  }

  void writeVinf (const std::string &path, const std::vector<std::pair<int, std::string>> &entries)
  {
    FILE *fp = std::fopen (path.c_str (), "w");
    CHECK (fp != nullptr);
    for (const auto &e : entries)
      {
	std::fprintf (fp, "%d %s\n", e.first, e.second.c_str ());
      }
    std::fclose (fp);
  }

  int countKind (const DiagnosticReport &rep, const char *kind)
  {
    int n = 0;
    for (const auto &it : rep.findings)
      {
	if (it.kind == kind)
	  {
	    n++;
	  }
      }
    return n;
  }

  /* Case 1: Multi-sector file (sects 1 and 2) with sect 2's stab bit cleared ->
   * file_sector_not_reserved (count 1, vol 0 sect 2, file 0|64), NO stale_file_entry, exit 2. */
  void caseMultiSectorUnreserved (const std::string &dir)
  {
    const std::string v0 = dir + "/c1_v0";
    const std::string vinf = dir + "/c1_vinf";
    /* Reserve sect 0 (sys) and sect 1 (header), leave sect 2 bit = 0. */
    writeVol (v0, 0, 4, 0x03);
    writeFileHeader (v0, 0, 64, FILE_HEAP, {{0, 1, 0x0FULL}, {0, 2, 0x0FULL}}, 50);
    writeVinf (vinf, {{-5, vinf}, {0, v0}});

    Options opts;
    opts.dbArg = vinf;
    opts.check = true;
    opts.noTracker = true;
    opts.fullSweep = true;

    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    CHECK (disc.discoverAll ());
    BufferPoolSnapshot bm;
    RecordInspector insp (vols, files);
    const auto unres = disc.unreservedSectorsSnapshot ();
    const DiagnosticReport rep = DiagnosticsEngine::evaluate (opts, vols, files, bm, insp, disc.sweepLeft (),
							      disc.dupSectorClaims (), disc.firstDupVol (),
							      disc.firstDupSect (), &unres);
    CHECK (countKind (rep, "file_sector_not_reserved") == 1);
    CHECK (countKind (rep, "stale_file_entry") == 0);
    CHECK (countKind (rep, "alloc_exceeds_reserved") == 0);
    CHECK (rep.shouldExit2 (opts));
    for (const auto &it : rep.findings)
      {
	if (it.kind == "file_sector_not_reserved")
	  {
	    CHECK (it.jsonBody.find ("\"count\": 1") != std::string::npos);
	    CHECK (it.jsonBody.find ("\"first_volid\": 0") != std::string::npos);
	    CHECK (it.jsonBody.find ("\"first_sectid\": 2") != std::string::npos);
	    CHECK (it.jsonBody.find ("\"first_vfid\": \"0|64\"") != std::string::npos);
	  }
      }
    std::printf ("  [1] multi-sector unreserved -> file_sector_not_reserved (exit 2): OK\n");
  }

  /* Case 2: Single-sector file whose only claimed sector is unreserved ->
   * stale_file_entry ONLY, NO duplicate file_sector_not_reserved. */
  void caseSingleSectorStaleOnly (const std::string &dir)
  {
    const std::string v0 = dir + "/c2_v0";
    const std::string v1 = dir + "/c2_v1";
    const std::string vinf = dir + "/c2_vinf";
    /* File header on vol 0 sect 1 (reserved so scan discovers header), claims ONLY vol 1 sect 1 (unreserved). */
    writeVol (v0, 0, 3, 0x03);
    writeVol (v1, 1, 3, 0x01); /* only sect 0 reserved */
    writeFileHeader (v0, 0, 64, FILE_HEAP, {{1, 1, 0x0FULL}}, 50);
    writeVinf (vinf, {{-5, vinf}, {0, v0}, {1, v1}});

    Options opts;
    opts.dbArg = vinf;
    opts.check = true;
    opts.noTracker = true;
    opts.fullSweep = true;

    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    CHECK (disc.discoverAll ());
    BufferPoolSnapshot bm;
    RecordInspector insp (vols, files);
    const auto unres = disc.unreservedSectorsSnapshot ();
    const DiagnosticReport rep = DiagnosticsEngine::evaluate (opts, vols, files, bm, insp, disc.sweepLeft (),
							      disc.dupSectorClaims (), disc.firstDupVol (),
							      disc.firstDupSect (), &unres);
    CHECK (countKind (rep, "stale_file_entry") == 1);
    CHECK (countKind (rep, "file_sector_not_reserved") == 0);
    std::printf ("  [2] single-sector unreserved -> stale_file_entry only (no duplicate): OK\n");
  }

  void writeFakeLgat (const std::string &path, const char *release)
  {
    std::vector<char> buf (512, 0);
    std::memcpy (buf.data () + 32, "CUBRID/LogActive", 16);
    std::memcpy (buf.data () + 32 + 32, release, std::strlen (release));
    const int fd = ::open (path.c_str (), O_CREAT | O_TRUNC | O_RDWR, 0644);
    CHECK (fd >= 0);
    CHECK (::write (fd, buf.data (), buf.size ()) == static_cast<ssize_t> (buf.size ()));
    ::close (fd);
  }

  /* Case 3: Unsupported storage_format (>= 5) skips file_sector_not_reserved. */
  void caseUnsupportedFormatSkipped (const std::string &dir)
  {
    const std::string v0 = dir + "/c3_v0";
    const std::string lg = dir + "/c3_lgat";
    const std::string vinf = dir + "/c3_vinf";
    writeVol (v0, 0, 4, 0x03, /*storageFormat=*/5);
    writeFakeLgat (lg, "11.5.0");
    writeFileHeader (v0, 0, 64, FILE_HEAP, {{0, 1, 0x0FULL}, {0, 2, 0x0FULL}}, 50);
    writeVinf (vinf, {{-5, vinf}, {-2, lg}, {0, v0}});

    Options opts;
    opts.dbArg = vinf;
    opts.check = true;
    opts.noTracker = true;
    opts.fullSweep = true;

    VolumeRepository vols;
    CHECK (vols.resolveAndOpen (opts));
    CHECK (vols.at (0).isUnsupportedStorageFormat ());
    FileRegistry files;
    FileDiscovery disc (vols, files, true, true);
    CHECK (disc.discoverAll ());
    BufferPoolSnapshot bm;
    RecordInspector insp (vols, files);
    const auto unres = disc.unreservedSectorsSnapshot ();
    CHECK (unres.empty ());
    const DiagnosticReport rep = DiagnosticsEngine::evaluate (opts, vols, files, bm, insp, disc.sweepLeft (),
							      disc.dupSectorClaims (), disc.firstDupVol (),
							      disc.firstDupSect (), &unres);
    CHECK (countKind (rep, "file_sector_not_reserved") == 0);
    CHECK (rep.findings.empty ());
    std::printf ("  [3] storage_format=5 -> no file_sector_not_reserved finding: OK\n");
  }

  /* Case 4: the claimed sector is on a supported volume, but the claiming file header is on a
   * volume with an unsupported format -> the claim itself cannot be trusted, no finding. */
  void caseHeaderVolumeUnsupported (const std::string &dir)
  {
    const std::string v0 = dir + "/c4_v0";
    const std::string v1 = dir + "/c4_v1";
    const std::string lg = dir + "/c4_lgat";
    const std::string vinf = dir + "/c4_vinf";
    for (int fmt : {1, 5})
      {
	writeVol (v0, 0, 4, 0x03, /*storageFormat=*/1);
	writeVol (v1, 1, 4, 0x03, /*storageFormat=*/fmt);
	writeFakeLgat (lg, "11.5.0");
	writeFileHeader (v1, 1, 64, FILE_HEAP, {{1, 1, 0x0FULL}, {0, 2, 0x0FULL}}, 50);
	writeVinf (vinf, {{-5, vinf}, {-2, lg}, {0, v0}, {1, v1}});

	Options opts;
	opts.dbArg = vinf;
	opts.check = true;
	opts.noTracker = true;
	opts.fullSweep = true;
	VolumeRepository vols;
	CHECK (vols.resolveAndOpen (opts));
	CHECK (vols.count () == 2);
	CHECK (vols.findByVolId (1)->isUnsupportedStorageFormat () == (fmt == 5));
	FileRegistry files;
	FileDiscovery disc (vols, files, true, true);
	CHECK (disc.discoverAll ());
	BufferPoolSnapshot bm;
	RecordInspector insp (vols, files);
	const auto unres = disc.unreservedSectorsSnapshot ();
	CHECK (unres.size () == 1);
	const DiagnosticReport rep = DiagnosticsEngine::evaluate (opts, vols, files, bm, insp, disc.sweepLeft (),
								  disc.dupSectorClaims (), disc.firstDupVol (),
								  disc.firstDupSect (), &unres);
	CHECK (countKind (rep, "file_sector_not_reserved") == (fmt == 5 ? 0 : 1));
      }
    std::printf ("  [4] file header on an unsupported-format volume -> no finding: OK\n");
  }
} // namespace

int main ()
{
  char tmpl[] = "/tmp/volmap-m2-repro.XXXXXX";
  char *d = ::mkdtemp (tmpl);
  CHECK (d != nullptr);
  const std::string dir (d);
  caseMultiSectorUnreserved (dir);
  caseSingleSectorStaleOnly (dir);
  caseUnsupportedFormatSkipped (dir);
  caseHeaderVolumeUnsupported (dir);
  std::string cmd = "rm -rf " + dir;
  CHECK (std::system (cmd.c_str ()) == 0);
  std::printf ("repro_m2_unreserved: PASS\n");
  return 0;
}
