#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/VolumeRepository.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace cub_volmap;

#define CHECK(cond)                                                                                       \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO_P2_3 CHECK FAILED at line %d: %s\n", __LINE__, #cond);            \
	  std::exit (1);                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  size_t fullVectorBytes (const FileRegistry &files)
  {
    size_t b = 0;
    for (int i = 0; i < files.count (); i++)
      {
	b += sizeof (FileEntry);
	b += files.at (i).sects.size () * sizeof (SectorRef);
      }
    b += static_cast<size_t> (kMaxFiles) * 2 * sizeof (int);
    return b;
  }

  void verifyReadSnapshot (const FileRegistry &files, const std::vector<VFID> &origVfids,
			   const std::vector<int> &origSects, int changedIdx, int expectAlloc)
  {
    for (size_t i = 0; i < origVfids.size (); i++)
      {
	const FileEntry &fe = files.at (static_cast<int> (i));
	CHECK (fe.vfid.volid == origVfids[i].volid);
	CHECK (fe.vfid.fileid == origVfids[i].fileid);
	if (static_cast<int> (i) == changedIdx)
	  {
	    CHECK (fe.allocPages == expectAlloc);
	  }
	else
	  {
	    CHECK (fe.allocPages == origSects[i]);
	  }
	if (!fe.isTombstone ())
	  {
	    CHECK (files.find (fe.vfid.volid, fe.vfid.fileid) == static_cast<int> (i));
	  }
      }
  }
} // namespace

int main (int argc, char **argv)
{
  if (argc < 2) { std::fprintf (stderr, "usage: repro_p2_3_copy_shadow <db_vinf>\n"); return 2; }
  const char *db = argv[1];
  Options opts;
  opts.dbArg = db;
  opts.fullSweep = false;
  VolumeRepository vols;
  CHECK (vols.resolveAndOpen (opts));
  FileRegistry files;
  FileDiscovery disc (vols, files, false, false);
  CHECK (disc.discoverAll ());
  const int n = files.count ();
  CHECK (n > 10);

  std::vector<VFID> origVfids;
  std::vector<int> origAlloc;
  for (int i = 0; i < n; i++)
    {
      origVfids.push_back (files.at (i).vfid);
      origAlloc.push_back (files.at (i).allocPages);
    }

  const size_t fullBytes = fullVectorBytes (files);

  /* Case 1: 0 entries changed during shadow refresh -> copyShadowToRead() copies 0 bytes. */
  CHECK (files.prepareShadow ());
  files.copyShadowToRead ();
#ifdef CHECK_DIRTY_COPY
  const size_t zeroDirtyBytes = files.lastCopyShadowBytes ();
  std::printf ("lbvdb files=%d full_estimate=%zu B | 0-dirty copy=%zu B\n", n, fullBytes, zeroDirtyBytes);
  CHECK (zeroDirtyBytes == 0);
#else
  std::printf ("lbvdb files=%d full_estimate=%zu B | BEFORE (always full copy, no dirty tracking)\n", n, fullBytes);
#endif
  verifyReadSnapshot (files, origVfids, origAlloc, -1, 0);
  files.commitShadow ();

  /* Case 2: 1 entry modified -> only that 1 entry is copied. */
  const int target = n / 2;
  const int newAlloc = origAlloc[static_cast<size_t> (target)] + 7;
  CHECK (files.prepareShadow ());
  files.writeAt (target).allocPages = newAlloc;
  files.copyShadowToRead ();
#ifdef CHECK_DIRTY_COPY
  const size_t oneDirtyBytes = files.lastCopyShadowBytes ();
  std::printf ("lbvdb files=%d | 1-dirty copy=%zu B (reduction=%.2f%%)\n", n, oneDirtyBytes,
	       100.0 * (1.0 - static_cast<double> (oneDirtyBytes) / static_cast<double> (fullBytes)));
  CHECK (oneDirtyBytes > 0);
  CHECK (oneDirtyBytes < fullBytes / 10);
#endif
  verifyReadSnapshot (files, origVfids, origAlloc, target, newAlloc);
  files.commitShadow ();

  /* Case 3: Invalidate + re-add (exercises freeList & index dirty tracking). */
  const VFID dropVfid = files.at (target).vfid;
  CHECK (files.prepareShadow ());
  files.writeInvalidate (target);
  files.copyShadowToRead ();
  CHECK (files.at (target).isTombstone ());
  CHECK (files.find (dropVfid.volid, dropVfid.fileid) == -1);
  files.commitShadow ();

  /* Verify freeList reuse via writeAdd copies properly to read side. */
  FILE_HEADER fh{};
  fh.self = dropVfid;
  fh.type = FILE_HEAP;
  fh.n_sector_total = 1;
  CHECK (files.prepareShadow ());
  const int added = files.writeAdd (fh);
  CHECK (added == target);
  files.copyShadowToRead ();
  CHECK (!files.at (target).isTombstone ());
  CHECK (files.find (dropVfid.volid, dropVfid.fileid) == target);
  files.commitShadow ();

#ifdef CHECK_DIRTY_COPY
  std::printf ("  ok  repro_p2_3_copy_shadow: dirty-only copy verified on lbvdb (%d files)\n", n);
#else
  std::printf ("  FAIL repro_p2_3_copy_shadow: baseline has no dirty tracking (full copy=%zu B)\n", fullBytes);
  return 1;
#endif
  return 0;
}
