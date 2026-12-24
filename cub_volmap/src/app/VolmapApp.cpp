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

#include "app/VolmapApp.hpp"
#include "core/DatabaseConfig.hpp"
#include "core/Options.hpp"
#include "analysis/DiagnosticsEngine.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "monitor/ProcessMonitor.hpp"
#include "render/BatchReporter.hpp"
#include "render/JsonReporter.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/DeepScanner.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"
#include "tui/InteractiveViewer.hpp"

#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace cub_volmap
{
  namespace
  {
    std::atomic<bool> gDeepStop{false};
    volatile sig_atomic_t gDeepStopSig = 0;

    void onDeepStopSignal (int sig) noexcept
    {
      gDeepStopSig = sig;
      gDeepStop.store (true, std::memory_order_relaxed);
    }

    struct FileCloser
    {
      void operator() (FILE *fp) const noexcept
      {
	if (fp != nullptr && fp != stdout)
	  {
	    std::fclose (fp);
	  }
      }
    };

    struct ProtectedFile
    {
      dev_t dev = 0;
      ino_t ino = 0;
      std::string path;
    };

    struct ProtectedDir
    {
      dev_t dev = 0;
      ino_t ino = 0;
      std::string path;
      bool unreadable = false;
    };

    struct UnreadableDir
    {
      std::string path;
      std::string reason;
      bool statFailed = false;
    };

    std::string canonicalPathOrRaw (const std::string &p)
    {
      char buf[4096];
      if (realpath (p.c_str (), buf) != nullptr)
	{
	  return std::string (buf);
	}
      if (p.size () > 1 && p.back () == '/')
	{
	  std::string trimmed = p;
	  while (trimmed.size () > 1 && trimmed.back () == '/')
	    {
	      trimmed.pop_back ();
	    }
	  return trimmed;
	}
      return p;
    }

    bool isPathSameOrInside (const std::string &child, const std::string &dir) noexcept
    {
      if (child.empty () || dir.empty ())
	{
	  return false;
	}
      if (dir == "/")
	{
	  return child[0] == '/';
	}
      if (child.size () < dir.size () || std::memcmp (child.data (), dir.data (), dir.size ()) != 0)
	{
	  return false;
	}
      return child.size () == dir.size () || child[dir.size ()] == '/';
    }

    void recordUnreadableDir (std::vector<UnreadableDir> &unreadable, const std::string &path, int err,
			      bool statFailed)
    {
      const std::string norm = canonicalPathOrRaw (path);
      for (const auto &u : unreadable)
	{
	  if (u.path == norm)
	    {
	      return;
	    }
	}
      unreadable.push_back (UnreadableDir{norm, std::strerror (err), statFailed});
    }

    std::string parentDirOf (const std::string &p)
    {
      const size_t slash = p.rfind ('/');
      if (slash == std::string::npos)
	{
	  return ".";
	}
      if (slash == 0)
	{
	  return "/";
	}
      return p.substr (0, slash);
    }

    std::string baseNameOf (const std::string &p)
    {
      const size_t slash = p.rfind ('/');
      return (slash == std::string::npos) ? p : p.substr (slash + 1);
    }

    bool isAllDigits (const char *s) noexcept
    {
      if (s == nullptr || s[0] == '\0')
	{
	  return false;
	}
      for (const unsigned char *p = reinterpret_cast<const unsigned char *> (s); *p != '\0'; p++)
	{
	  if (!std::isdigit (*p))
	    {
	      return false;
	    }
	}
      return true;
    }

    bool isReservedDbFilename (const std::string &name, const std::string &dbName) noexcept
    {
      if (name.empty () || dbName.empty ())
	{
	  return false;
	}
      const size_t dlen = dbName.size ();
      if (strncasecmp (name.c_str (), dbName.c_str (), dlen) != 0)
	{
	  return false;
	}
      const char *suf = name.c_str () + dlen;
      if (suf[0] == '\0')
	{
	  return true;
	}
      static const char *const kExactSuffixes[] = {"_vinf", "_bkvinf", "_lginf", "_lgat", "_dwb", "_keys", nullptr};
      for (int i = 0; kExactSuffixes[i] != nullptr; i++)
	{
	  if (strcasecmp (suf, kExactSuffixes[i]) == 0)
	    {
	      return true;
	    }
	}
      if (strncasecmp (suf, "_lgar", 5) == 0)
	{
	  return true;
	}
      if (strncasecmp (suf, "_bk", 3) == 0 && std::isdigit (static_cast<unsigned char> (suf[3])))
	{
	  return true;
	}
      const size_t slen = std::strlen (suf);
      if (slen >= 6 && strcasecmp (suf + slen - 6, "__lock") == 0)
	{
	  return true;
	}
      if ((strncasecmp (suf, "_t", 2) == 0 || strncasecmp (suf, "_x", 2) == 0) && isAllDigits (suf + 2))
	{
	  return true;
	}
      return false;
    }

    const ProtectedFile *findProtectedMatch (const struct stat &st, const std::vector<ProtectedFile> &prot) noexcept
    {
      for (const auto &pf : prot)
	{
	  if (pf.dev == st.st_dev && pf.ino == st.st_ino)
	    {
	      return &pf;
	    }
	}
      return nullptr;
    }

    const ProtectedDir *findProtectedDirMatch (const struct stat &st, const std::vector<ProtectedDir> &dirs) noexcept
    {
      for (const auto &pd : dirs)
	{
	  if (pd.dev == st.st_dev && pd.ino == st.st_ino)
	    {
	      return &pd;
	    }
	}
      return nullptr;
    }

    bool addProtectedPath (const std::string &p, bool failOnErr, std::vector<ProtectedDir> &dirs,
			   std::vector<ProtectedFile> &prot, std::vector<UnreadableDir> &unreadable)
    {
      if (p.empty ())
	{
	  return true;
	}
      struct stat st{};
      if (stat (p.c_str (), &st) == 0)
	{
	  prot.push_back (ProtectedFile{st.st_dev, st.st_ino, p});
	  return true;
	}
      const int err = errno;
      if (err == ENOENT || err == ENOTDIR || !failOnErr)
	{
	  return true;
	}
      if (err == EACCES || err == EPERM)
	{
	  const std::string par = parentDirOf (p);
	  struct stat pst{};
	  if (stat (par.c_str (), &pst) == 0)
	    {
	      if (findProtectedDirMatch (pst, dirs) == nullptr)
		{
		  dirs.push_back (ProtectedDir{pst.st_dev, pst.st_ino, par, true});
		}
	      else
		{
		  for (auto &pd : dirs)
		    {
		      if (pd.dev == pst.st_dev && pd.ino == pst.st_ino)
			{
			  pd.unreadable = true;
			  break;
			}
		    }
		}
	      recordUnreadableDir (unreadable, par, err, false);
	    }
	  else
	    {
	      recordUnreadableDir (unreadable, p, err, true);
	    }
	  return true;
	}
      std::fprintf (stderr, "volmap: refusing to write output: cannot inspect protected path '%s': %s\n",
		    p.c_str (), std::strerror (err));
      return false;
    }

    bool scanProtectedDir (const std::string &dir, bool mustExist, const std::string &dbName,
			   std::vector<ProtectedDir> &dirs, std::vector<ProtectedFile> &prot,
			   std::vector<UnreadableDir> &unreadable)
    {
      if (dir.empty ())
	{
	  return true;
	}
      struct stat dst{};
      if (stat (dir.c_str (), &dst) != 0)
	{
	  const int err = errno;
	  if (!mustExist && err == ENOENT)
	    {
	      return true;
	    }
	  if (err == EACCES || err == EPERM)
	    {
	      recordUnreadableDir (unreadable, dir, err, true);
	      return true;
	    }
	  std::fprintf (stderr, "volmap: refusing to write output: cannot inspect database directory '%s': %s\n",
			dir.c_str (), std::strerror (err));
	  return false;
	}
      if (findProtectedDirMatch (dst, dirs) != nullptr)
	{
	  return true;
	}
      dirs.push_back (ProtectedDir{dst.st_dev, dst.st_ino, dir, false});

      DIR *d = opendir (dir.c_str ());
      if (d == nullptr)
	{
	  const int err = errno;
	  if (err == EACCES || err == EPERM)
	    {
	      dirs.back ().unreadable = true;
	      recordUnreadableDir (unreadable, dir, err, false);
	      return true;
	    }
	  std::fprintf (stderr, "volmap: refusing to write output: cannot read database directory '%s': %s\n",
			dir.c_str (), std::strerror (err));
	  return false;
	}
      const std::string prefix = (dir == "/") ? "/" : (dir.back () == '/' ? dir : (dir + "/"));
      bool ok = true;
      struct dirent *de = nullptr;
      while ((de = readdir (d)) != nullptr)
	{
	  if (std::strcmp (de->d_name, ".") == 0 || std::strcmp (de->d_name, "..") == 0)
	    {
	      continue;
	    }
	  if (isReservedDbFilename (de->d_name, dbName))
	    {
	      if (!addProtectedPath (prefix + de->d_name, true, dirs, prot, unreadable))
		{
		  ok = false;
		  break;
		}
	    }
	}
      closedir (d);
      return ok;
    }

    bool collectVinfProtected (const std::string &vinfPath, const std::string &dbName,
			       std::vector<ProtectedDir> &dirs, std::vector<ProtectedFile> &prot,
			       std::vector<UnreadableDir> &unreadable)
    {
      if (vinfPath.empty ())
	{
	  return true;
	}
      if (!addProtectedPath (vinfPath, true, dirs, prot, unreadable))
	{
	  return false;
	}
      std::vector<VinfEntry> entries;
      if (!DatabaseConfig::readVinfEntries (vinfPath, entries, false))
	{
	  std::fprintf (stderr, "volmap: refusing to write output: cannot read '%s'\n", vinfPath.c_str ());
	  return false;
	}
      for (const auto &e : entries)
	{
	  if (!addProtectedPath (e.path, true, dirs, prot, unreadable))
	    {
	      return false;
	    }
	  if (e.volid < 0 && !e.path.empty ()
	      && !scanProtectedDir (parentDirOf (e.path), true, dbName, dirs, prot, unreadable))
	    {
	      return false;
	    }
	}
      return true;
    }

    bool scanHaCopyLogDirs (const std::string &haBase, const std::string &dbName,
			    std::vector<ProtectedDir> &dirs, std::vector<ProtectedFile> &prot,
			    std::vector<UnreadableDir> &unreadable)
    {
      if (haBase.empty () || dbName.empty ())
	{
	  return true;
	}
      DIR *d = opendir (haBase.c_str ());
      if (d == nullptr)
	{
	  const int err = errno;
	  if (err == ENOENT)
	    {
	      return true;
	    }
	  if (err == EACCES || err == EPERM)
	    {
	      struct stat hst{};
	      if (stat (haBase.c_str (), &hst) == 0)
		{
		  if (findProtectedDirMatch (hst, dirs) == nullptr)
		    {
		      dirs.push_back (ProtectedDir{hst.st_dev, hst.st_ino, haBase, true});
		    }
		  recordUnreadableDir (unreadable, haBase, err, false);
		}
	      else
		{
		  recordUnreadableDir (unreadable, haBase, err, true);
		}
	      return true;
	    }
	  std::fprintf (stderr, "volmap: refusing to write output: cannot read HA log directory '%s': %s\n",
			haBase.c_str (), std::strerror (err));
	  return false;
	}
      const std::string prefix = (haBase == "/") ? "/" : (haBase.back () == '/' ? haBase : (haBase + "/"));
      const std::string match = dbName + "_";
      bool ok = true;
      struct dirent *de = nullptr;
      while ((de = readdir (d)) != nullptr)
	{
	  if (strncasecmp (de->d_name, match.c_str (), match.size ()) != 0)
	    {
	      continue;
	    }
	  const std::string sub = prefix + de->d_name;
	  struct stat st{};
	  if (stat (sub.c_str (), &st) == 0 && S_ISDIR (st.st_mode))
	    {
	      if (!scanProtectedDir (sub, false, dbName, dirs, prot, unreadable))
		{
		  ok = false;
		  break;
		}
	    }
	  else if (errno == EACCES || errno == EPERM)
	    {
	      recordUnreadableDir (unreadable, sub, errno, true);
	    }
	}
      closedir (d);
      return ok;
    }

    bool collectAuxProtected (const Options &opts, const std::string &dbName,
			      std::vector<ProtectedDir> &dirs, std::vector<ProtectedFile> &prot,
			      std::vector<UnreadableDir> &unreadable)
    {
      if (!addProtectedPath (opts.dbArg, true, dirs, prot, unreadable)
	  || !addProtectedPath (opts.bufmapPath, true, dirs, prot, unreadable))
	{
	  return false;
	}
      std::string tdePath;
      if (DatabaseConfig::readTdeKeysFilePath (dbName, tdePath)
	  && !scanProtectedDir (tdePath, false, dbName, dirs, prot, unreadable))
	{
	  return false;
	}
      std::string haBase;
      if (!DatabaseConfig::readHaCopyLogBase (dbName, haBase))
	{
	  const char *envDbs = std::getenv ("CUBRID_DATABASES");
	  if (envDbs != nullptr && envDbs[0] != '\0')
	    {
	      haBase = envDbs;
	    }
	}
      if (!scanHaCopyLogDirs (haBase, dbName, dirs, prot, unreadable))
	{
	  return false;
	}
      const char *envDbs = std::getenv ("CUBRID_DATABASES");
      if (envDbs != nullptr && envDbs[0] != '\0'
	  && !addProtectedPath (std::string (envDbs) + "/databases.txt", true, dirs, prot, unreadable))
	{
	  return false;
	}
      const char *envCub = std::getenv ("CUBRID");
      if (envCub != nullptr && envCub[0] != '\0'
	  && !addProtectedPath (std::string (envCub) + "/databases/databases.txt", true, dirs, prot, unreadable))
	{
	  return false;
	}
      return true;
    }

    bool collectProtectedTargets (const Options &opts, const VolumeRepository &vols,
				  std::vector<ProtectedDir> &dirs, std::vector<ProtectedFile> &prot,
				  std::vector<UnreadableDir> &unreadable)
    {
      for (int vi = 0; vi < vols.count (); vi++)
	{
	  const Volume &v = vols.at (vi);
	  if (v.inodeNum () != 0)
	    {
	      prot.push_back (ProtectedFile{v.inodeDev (), v.inodeNum (), v.path ()});
	    }
	  if (!addProtectedPath (v.path (), true, dirs, prot, unreadable))
	    {
	      return false;
	    }
	}
      for (const auto &sk : vols.skipped ())
	{
	  if (!addProtectedPath (sk.path, true, dirs, prot, unreadable))
	    {
	      return false;
	    }
	}
      if (!collectVinfProtected (vols.vinfPath (), vols.dbName (), dirs, prot, unreadable)
	  || !addProtectedPath (vols.activeLogPath (), true, dirs, prot, unreadable))
	{
	  return false;
	}
      if (!vols.activeLogPath ().empty ()
	  && !scanProtectedDir (parentDirOf (vols.activeLogPath ()), true, vols.dbName (), dirs, prot, unreadable))
	{
	  return false;
	}
      if (!vols.baseDir ().empty ()
	  && !scanProtectedDir (vols.baseDir (), true, vols.dbName (), dirs, prot, unreadable))
	{
	  return false;
	}
      if (!vols.tempPath ().empty ()
	  && !scanProtectedDir (vols.tempPath (), !opts.tempPath.empty (), vols.dbName (), dirs, prot, unreadable))
	{
	  return false;
	}
      return collectAuxProtected (opts, vols.dbName (), dirs, prot, unreadable);
    }

    bool checkTargetParentDir (const std::string &path, const std::string &dbName,
			       const std::vector<ProtectedDir> &dirs,
			       const std::vector<UnreadableDir> &unreadable)
    {
      const std::string parent = parentDirOf (path);
      struct stat pst{};
      if (stat (parent.c_str (), &pst) != 0)
	{
	  const int err = errno;
	  std::fprintf (stderr, "volmap: cannot inspect output directory '%s': %s\n", parent.c_str (),
			std::strerror (err));
	  return false;
	}
      const ProtectedDir *dhit = findProtectedDirMatch (pst, dirs);
      if (dhit != nullptr)
	{
	  if (!unreadable.empty ())
	    {
	      std::fprintf (stderr,
			    "volmap: refusing to write output '%s' inside protected directory '%s'"
			    " (protected directory listing incomplete)\n",
			    path.c_str (), dhit->path.c_str ());
	      return false;
	    }
	  if (!dbName.empty () && isReservedDbFilename (baseNameOf (path), dbName))
	    {
	      std::fprintf (stderr, "volmap: refusing to overwrite/create database file '%s' in protected directory '%s'\n",
			    path.c_str (), dhit->path.c_str ());
	      return false;
	    }
	}
      if (!unreadable.empty ())
	{
	  const std::string canonParent = canonicalPathOrRaw (parent);
	  for (const auto &u : unreadable)
	    {
	      if (u.statFailed && isPathSameOrInside (canonParent, u.path))
		{
		  std::fprintf (stderr,
				"volmap: refusing to write output '%s' inside unreadable protected path '%s'\n",
				path.c_str (), u.path.c_str ());
		  return false;
		}
	    }
	}
      return true;
    }

    bool resolveDanglingLinkTarget (const std::string &outPath, std::string &targetOut)
    {
      std::string cur = outPath;
      for (int hop = 0; hop < 8; hop++)
	{
	  struct stat lst{};
	  if (lstat (cur.c_str (), &lst) != 0)
	    {
	      if (errno == ENOENT)
		{
		  targetOut = cur;
		  return true;
		}
	      std::fprintf (stderr, "volmap: cannot inspect output symlink '%s': %s\n", cur.c_str (),
			    std::strerror (errno));
	      return false;
	    }
	  if (!S_ISLNK (lst.st_mode))
	    {
	      targetOut = cur;
	      return true;
	    }
	  char buf[4096];
	  const ssize_t n = readlink (cur.c_str (), buf, sizeof (buf) - 1);
	  if (n < 0)
	    {
	      std::fprintf (stderr, "volmap: cannot read output symlink '%s': %s\n", cur.c_str (),
			    std::strerror (errno));
	      return false;
	    }
	  buf[n] = '\0';
	  if (buf[0] == '/')
	    {
	      cur = buf;
	    }
	  else
	    {
	      const std::string p = parentDirOf (cur);
	      cur = (p == "/") ? (std::string ("/") + buf) : (p + "/" + buf);
	    }
	}
      std::fprintf (stderr, "volmap: refusing to write output '%s': too many symlink levels\n", outPath.c_str ());
      return false;
    }

    bool checkOutputBeforeOpen (const std::string &outPath, const std::string &dbName,
				const std::vector<ProtectedDir> &dirs, const std::vector<ProtectedFile> &prot,
				const std::vector<UnreadableDir> &unreadable)
    {
      if (outPath.empty () || outPath.back () == '/')
	{
	  std::fprintf (stderr, "volmap: invalid output file path '%s'\n", outPath.c_str ());
	  return false;
	}
      if (!unreadable.empty ())
	{
	  if (!checkTargetParentDir (outPath, dbName, dirs, unreadable))
	    {
	      return false;
	    }
	  std::string linkTarget;
	  if (!resolveDanglingLinkTarget (outPath, linkTarget))
	    {
	      return false;
	    }
	  if (linkTarget != outPath && !checkTargetParentDir (linkTarget, dbName, dirs, unreadable))
	    {
	      return false;
	    }
	}
      struct stat preSt{};
      if (stat (outPath.c_str (), &preSt) == 0)
	{
	  if (S_ISDIR (preSt.st_mode))
	    {
	      std::fprintf (stderr, "volmap: refusing to overwrite directory '%s'\n", outPath.c_str ());
	      return false;
	    }
	  if (S_ISBLK (preSt.st_mode))
	    {
	      std::fprintf (stderr, "volmap: refusing to write output to block device '%s'\n", outPath.c_str ());
	      return false;
	    }
	  const ProtectedFile *hit = findProtectedMatch (preSt, prot);
	  if (hit != nullptr)
	    {
	      std::fprintf (stderr, "volmap: refusing to overwrite input/database file '%s' (same file as '%s')\n",
			    outPath.c_str (), hit->path.c_str ());
	      return false;
	    }
	  if (!unreadable.empty () && S_ISREG (preSt.st_mode) && preSt.st_nlink > 1)
	    {
	      std::fprintf (stderr,
			    "volmap: refusing to overwrite hard-linked output file '%s' (nlink=%lu)"
			    " while protected directory could not be inspected\n",
			    outPath.c_str (), static_cast<unsigned long> (preSt.st_nlink));
	      return false;
	    }
	  return true;
	}
      if (errno != ENOENT)
	{
	  const int err = errno;
	  std::fprintf (stderr, "volmap: cannot inspect output file '%s': %s\n", outPath.c_str (),
			std::strerror (err));
	  return false;
	}
      if (unreadable.empty ())
	{
	  if (!checkTargetParentDir (outPath, dbName, dirs, unreadable))
	    {
	      return false;
	    }
	  std::string linkTarget;
	  if (!resolveDanglingLinkTarget (outPath, linkTarget))
	    {
	      return false;
	    }
	  if (linkTarget != outPath && !checkTargetParentDir (linkTarget, dbName, dirs, unreadable))
	    {
	      return false;
	    }
	}
      return true;
    }

    FILE *openSafeOutputFile (const Options &opts, const VolumeRepository &vols)
    {
      std::vector<ProtectedDir> dirs;
      std::vector<ProtectedFile> prot;
      std::vector<UnreadableDir> unreadable;
      if (!collectProtectedTargets (opts, vols, dirs, prot, unreadable))
	{
	  return nullptr;
	}
      if (!checkOutputBeforeOpen (opts.outputFile, vols.dbName (), dirs, prot, unreadable))
	{
	  return nullptr;
	}

      /* Open without O_TRUNC and re-verify (dev, ino) on the open fd before truncating. */
      const int fd = open (opts.outputFile.c_str (), O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
      if (fd < 0)
	{
	  std::fprintf (stderr, "volmap: cannot open output file %s: %s\n", opts.outputFile.c_str (),
			std::strerror (errno));
	  return nullptr;
	}
      struct stat outSt{};
      if (fstat (fd, &outSt) != 0)
	{
	  const int err = errno;
	  close (fd);
	  std::fprintf (stderr, "volmap: cannot stat output file %s: %s\n", opts.outputFile.c_str (),
			std::strerror (err));
	  return nullptr;
	}
      if (S_ISBLK (outSt.st_mode))
	{
	  close (fd);
	  std::fprintf (stderr, "volmap: refusing to write output to block device '%s'\n", opts.outputFile.c_str ());
	  return nullptr;
	}
      const ProtectedFile *hit = findProtectedMatch (outSt, prot);
      if (hit != nullptr)
	{
	  close (fd);
	  std::fprintf (stderr, "volmap: refusing to overwrite input/database file '%s' (same file as '%s')\n",
			opts.outputFile.c_str (), hit->path.c_str ());
	  return nullptr;
	}
      if (!unreadable.empty () && S_ISREG (outSt.st_mode) && outSt.st_nlink > 1)
	{
	  close (fd);
	  std::fprintf (stderr,
			"volmap: refusing to overwrite hard-linked output file '%s' (nlink=%lu)"
			" while protected directory could not be inspected\n",
			opts.outputFile.c_str (), static_cast<unsigned long> (outSt.st_nlink));
	  return nullptr;
	}
      if (S_ISREG (outSt.st_mode) && ftruncate (fd, 0) != 0)
	{
	  const int err = errno;
	  close (fd);
	  std::fprintf (stderr, "volmap: cannot truncate output file %s: %s\n", opts.outputFile.c_str (),
			std::strerror (err));
	  return nullptr;
	}
      FILE *fp = fdopen (fd, "w");
      if (fp == nullptr)
	{
	  const int err = errno;
	  close (fd);
	  std::fprintf (stderr, "volmap: cannot open output file %s: %s\n", opts.outputFile.c_str (),
			std::strerror (err));
	  return nullptr;
	}
      for (const auto &u : unreadable)
	{
	  std::fprintf (stderr,
			"volmap: warning: could not inspect protected directory '%s' (%s);"
			" allowing output '%s' outside protected directories\n",
			u.path.c_str (), u.reason.c_str (), opts.outputFile.c_str ());
	}
      return fp;
    }
  } // namespace

  int VolmapApp::run (int argc, char **argv)
  {
    Options opts;
    const ParseStatus ps = OptionParser::parse (argc, argv, opts);
    if (ps == ParseStatus::Help)
      {
	OptionParser::printUsage (argv[0]);
	return EXIT_SUCCESS;
      }
    if (ps == ParseStatus::Version)
      {
	OptionParser::printVersion ();
	return EXIT_SUCCESS;
      }
    if (ps == ParseStatus::Error)
      {
	return EXIT_FAILURE;
      }
    if (opts.interactive && (!isatty (0) || !isatty (fileno (stdout))))
      {
	std::fprintf (stderr, "volmap: -i requires a terminal on stdin and stdout\n");
	return EXIT_FAILURE;
      }

    /* 1. Resolve & open volumes. */
    VolumeRepository vols;
    if (!vols.resolveAndOpen (opts))
      {
	vols.warnIfUnsupported (opts.volFilter);
	return EXIT_FAILURE;
      }
    if (!vols.dbName ().empty ())
      {
	opts.dbName = vols.dbName ();
      }

    /* Verify every volume id requested via -V exists (prevents silent exit 0 on typos). */
    if (!vols.validateRequestedVolumes (opts.volFilter))
      {
	vols.warnIfUnsupported (opts.volFilter);
	return EXIT_FAILURE;
      }

    if (opts.interactive)
      {
	bool hasSelectedVol = false;
	for (int vi = 0; vi < vols.count (); vi++)
	  {
	    if (opts.volFilter.isSelected (vols.at (vi).volId ()))
	      {
		hasSelectedVol = true;
		break;
	      }
	  }
	if (!hasSelectedVol)
	  {
	    std::fprintf (stderr, "%s\n",
			  (vols.count () == 0) ? "volmap: no volume could be opened - nothing to browse"
					       : "volmap: no selected volume could be opened - nothing to browse");
	    vols.warnIfUnsupported (opts.volFilter);
	    return 3;
	  }
      }

    /* 2. Environment monitors (/proc only). */
    ProcessMonitor proc;
    proc.scan (opts.dbName, vols.vinfPath (), vols.logInfo ().release, vols.activeLogPath ());

    DiskIoMonitor io;
    if (vols.count () > 0)
      {
	int ioVi = 0;
	for (int vi = 0; vi < vols.count (); vi++)
	  {
	    if (opts.volFilter.isSelected (vols.at (vi).volId ()))
	      {
		ioVi = vi;
		break;
	      }
	  }
	io.begin (vols.at (ioVi).path (), proc.snapshot ().serverPid);
      }

    /* 3. File discovery (tracker + probe, or progressive for -i). */
    FileRegistry files;
    files.setQuiet (opts.interactive);
    FileDiscovery discovery (vols, files, opts.noTracker, opts.fullSweep);
    if (opts.interactive)
      {
	discovery.beginProgressive ();
      }
    else
      {
	if (!discovery.discoverAll ())
	  {
	    return EXIT_FAILURE;
	  }
	if (discovery.sweepLeft () > 0)
	  {
	    std::fprintf (stderr,
			  "volmap: %ld reserved sectors still have no owner after the first pass - more than %d,"
			  " so their pages were not probed; --full-sweep probes them\n",
			  discovery.sweepLeft (), kAutoSweepMax);
	  }
      }

    /* 4. Optional OS page-cache residency (-m) in batch text mode. */
    if (opts.residency && !opts.interactive)
      {
	if (opts.json)
	  {
	    std::fprintf (stderr, "volmap: -m/--residency skipped (--format=json does not emit residency metrics)\n");
	  }
	else
	  {
	    for (int vi = 0; vi < vols.count (); vi++)
	      {
		if (opts.volFilter.isSelected (vols.at (vi).volId ()))
		  {
		    (void) vols.at (vi).readResidency ();
		  }
	      }
	  }
      }

    /* 5. Optional buffer-pool snapshot (--bufmap). */
    BufferPoolSnapshot bufmap;
    if (!opts.bufmapPath.empty ())
      {
	bufmap.configure (opts.bufmapPath, opts.dbName);
	if (!bufmap.load (vols) && !opts.interactive)
	  {
	    std::fprintf (stderr, "volmap: %s\n", bufmap.summary ().c_str ());
	  }
      }

    /* 6. Optional refresh loop hook (VOLMAP_REFRESH_LOOPS). */
    if (!opts.interactive && std::getenv ("VOLMAP_REFRESH_LOOPS") != nullptr)
      {
	const int loops = std::atoi (std::getenv ("VOLMAP_REFRESH_LOOPS"));
	const char *rs = std::getenv ("VOLMAP_REFRESH_SLEEP");
	if (rs != nullptr && std::atoi (rs) > 0)
	  {
	    sleep (static_cast<unsigned> (std::atoi (rs)));
	  }
	for (int li = 0; li < loops; li++)
	  {
	    (void) discovery.refresh ();
	    std::fprintf (stderr, "refresh %d: %ld files from cache, %ld re-walked, tracker %s\n",
			  li + 1, discovery.lastRefreshCached (), discovery.lastRefreshWalked (),
			  discovery.lastRefreshTrackerWalked () ? "re-walked" : "unchanged, skipped");
	  }
      }

    /* 7. Optional L4 deep scan (--deep) in batch text mode. */
    if (opts.deep && !opts.interactive)
      {
	if (opts.json)
	  {
	    std::fprintf (stderr, "volmap: --deep scan skipped (--format=json does not emit deep scan metrics)\n");
	  }
	else
	  {
	    std::string hr;
	    if (proc.holdReason (hr))
	      {
		std::fprintf (stderr, "volmap: --deep scan skipped (%s)\n", hr.c_str ());
	      }
	    else
	      {
		if (!DeepScanner::verifyMincoreTrust (vols, opts.volFilter))
		  {
		    return EXIT_FAILURE;
		  }
		gDeepStop.store (false, std::memory_order_relaxed);
		gDeepStopSig = 0;
		struct sigaction sa{}, oldInt{}, oldTerm{};
		sa.sa_handler = onDeepStopSignal;
		sigemptyset (&sa.sa_mask);
		(void) sigaction (SIGINT, &sa, &oldInt);
		(void) sigaction (SIGTERM, &sa, &oldTerm);
		const bool deepDone = DeepScanner::scan (vols, opts.volFilter, opts.ioLimitMbS, &io,
							 proc.snapshot ().serverPid, &gDeepStop);
		(void) sigaction (SIGINT, &oldInt, nullptr);
		(void) sigaction (SIGTERM, &oldTerm, nullptr);
		if (!deepDone)
		  {
		    std::fprintf (stderr, "volmap: --deep scan interrupted\n");
		    return (gDeepStopSig == SIGTERM) ? 143 : 130;
		  }
	      }
	  }
      }

    /* 8. Open output file (deferred until DB open & discovery succeed) and emit presentation. */
    std::unique_ptr<FILE, FileCloser> outGuard;
    FILE *outfp = stdout;
    if (!opts.interactive && !opts.outputFile.empty ())
      {
	outfp = openSafeOutputFile (opts, vols);
	if (outfp == nullptr)
	  {
	    return EXIT_FAILURE;
	  }
	outGuard.reset (outfp);
      }

    RecordInspector inspector (vols, files);
    DiagnosticReport diag;
    if (opts.interactive)
      {
	InteractiveViewer viewer (opts, vols, files, discovery, bufmap, proc, io, inspector);
	if (!viewer.run ())
	  {
	    return EXIT_FAILURE;
	  }
      }
    else
      {
	std::unique_ptr<Reporter> reporter;
	if (opts.json)
	  {
	    reporter = std::make_unique<JsonReporter> (opts, vols, files, discovery, bufmap, proc, io, inspector);
	  }
	else
	  {
	    reporter = std::make_unique<BatchReporter> (opts, vols, files, discovery, bufmap, proc, io, inspector);
	  }
	diag = reporter->emit (outfp);
	bool writeErr = (std::ferror (outfp) != 0);
	if (std::fflush (outfp) != 0)
	  {
	    writeErr = true;
	  }
	if (outGuard)
	  {
	    FILE *fp = outGuard.release ();
	    if (std::fclose (fp) != 0)
	      {
		writeErr = true;
	      }
	  }
	if (writeErr)
	  {
	    std::fprintf (stderr, "volmap: error writing output%s%s\n",
			  opts.outputFile.empty () ? "" : " to ",
			  opts.outputFile.empty () ? "" : opts.outputFile.c_str ());
	    return EXIT_FAILURE;
	  }
      }

    /* Compute exit code BEFORE RAII teardown (zero use-after-free risk!). */
    const bool exitCheck = diag.shouldExit2 (opts);
    const bool hasIncomplete = (vols.skippedSelectedCount (opts.volFilter) > 0)
			       || vols.hasUnsupportedSelected (opts.volFilter);

    vols.warnIfUnsupported (opts.volFilter);
    return exitCheck ? 2 : (hasIncomplete ? 3 : EXIT_SUCCESS);
  }
} // namespace cub_volmap
