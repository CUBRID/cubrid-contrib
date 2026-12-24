#include "core/DatabaseConfig.hpp"
#include "ondisk/CubridHeaders.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace cub_volmap;

#define REPRO_CHECK(cond)                                                                                 \
  do                                                                                                      \
    {                                                                                                     \
      if (!(cond))                                                                                        \
	{                                                                                                 \
	  std::fprintf (stderr, "REPRO2 CHECK FAILED at line %d: %s\n", __LINE__, #cond);                \
	  std::abort ();                                                                                  \
	}                                                                                                 \
    }                                                                                                     \
  while (0)

namespace
{
  void writeDummyFile (const std::string &p, const char *txt)
  {
    FILE *fp = std::fopen (p.c_str (), "wb");
    REPRO_CHECK (fp != nullptr);
    std::fputs (txt, fp);
    std::fclose (fp);
  }

  void writeMinVol (const std::string &p)
  {
    std::vector<char> z (16384, 0);
    auto *vhdr = reinterpret_cast<DISK_VOLUME_HEADER *> (z.data () + userAreaOffset ());
    std::memcpy (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME));
    vhdr->iopagesize = 16384;
    vhdr->volid = 0;
    vhdr->purpose = DB_PERMANENT_DATA_PURPOSE;
    vhdr->sect_npgs = kSectNPages;
    vhdr->nsect_total = 2;
    vhdr->stab_npages = 1;
    vhdr->stab_first_page = 1;
    vhdr->boot_hfid = {{-1, -1}, -1};
    FILE *fp = std::fopen (p.c_str (), "wb");
    REPRO_CHECK (fp != nullptr);
    std::fwrite (z.data (), 1, z.size (), fp);
    std::fclose (fp);
  }

  void checkCase (const std::string &arg, const std::string &cwd, const std::string &dbsDir,
		  bool wantOk, ResolvedInputKind wantKind, const std::string &wantPathSubstr)
  {
    char oldCwd[4096];
    REPRO_CHECK (getcwd (oldCwd, sizeof (oldCwd)) != nullptr);
    REPRO_CHECK (chdir (cwd.c_str ()) == 0);
    if (dbsDir.empty ())
      {
	unsetenv ("CUBRID_DATABASES");
      }
    else
      {
	setenv ("CUBRID_DATABASES", dbsDir.c_str (), 1);
      }
    unsetenv ("CUBRID");

    ResolvedInput out;
    const bool ok = DatabaseConfig::resolveInput (arg, out);
    REPRO_CHECK (ok == wantOk);
    if (wantOk)
      {
	REPRO_CHECK (out.kind == wantKind);
	REPRO_CHECK (out.path.find (wantPathSubstr) != std::string::npos);
      }
    REPRO_CHECK (chdir (oldCwd) == 0);
  }
} // namespace

int main ()
{
  const std::string base = "/tmp/volmap_repro2_" + std::to_string (getpid ());
  (void) std::system (("rm -rf " + base).c_str ());
  REPRO_CHECK (mkdir (base.c_str (), 0755) == 0);

  const std::string dbTxtDir = base + "/dbtxt";
  const std::string regDir = base + "/regdb";
  REPRO_CHECK (mkdir (dbTxtDir.c_str (), 0755) == 0);
  REPRO_CHECK (mkdir (regDir.c_str (), 0755) == 0);

  writeMinVol (regDir + "/mydb");
  writeDummyFile (regDir + "/mydb_vinf", ("0 " + regDir + "/mydb\n").c_str ());
  writeDummyFile (dbTxtDir + "/databases.txt",
		  ("mydb " + regDir + " localhost " + regDir + " file:" + regDir + "\n").c_str ());

  const std::string dirEmpty = base + "/empty";
  const std::string dirVolOnly = base + "/volonly";
  const std::string dirBothSame = base + "/bothsame";
  const std::string dirVinfOnly = base + "/vinfonly";
  const std::string dirNoise = base + "/noise";
  REPRO_CHECK (mkdir (dirEmpty.c_str (), 0755) == 0);
  REPRO_CHECK (mkdir (dirVolOnly.c_str (), 0755) == 0);
  REPRO_CHECK (mkdir (dirBothSame.c_str (), 0755) == 0);
  REPRO_CHECK (mkdir (dirVinfOnly.c_str (), 0755) == 0);
  REPRO_CHECK (mkdir (dirNoise.c_str (), 0755) == 0);

  writeMinVol (dirVolOnly + "/mydb");
  writeMinVol (dirBothSame + "/mydb");
  writeDummyFile (dirBothSame + "/mydb_vinf", ("0 " + dirBothSame + "/mydb\n").c_str ());
  writeDummyFile (dirVinfOnly + "/mydb_vinf", ("0 " + dirVolOnly + "/mydb\n").c_str ());
  writeDummyFile (dirNoise + "/mydb", "not a volume or vinf\n");

  const int savedStderr = ::dup (STDERR_FILENO);
  REPRO_CHECK (savedStderr >= 0);
  REPRO_CHECK (std::freopen ("/dev/null", "w", stderr) != nullptr);

  checkCase ("mydb", dirEmpty, "", false, ResolvedInputKind::Vinf, "");
  checkCase ("mydb", dirEmpty, dbTxtDir, true, ResolvedInputKind::Vinf, regDir + "/mydb_vinf");
  checkCase ("mydb", dirVinfOnly, "", true, ResolvedInputKind::Vinf, "./mydb_vinf");
  checkCase ("mydb", dirVinfOnly, dbTxtDir, false, ResolvedInputKind::Vinf, "");
  checkCase ("mydb", dirVolOnly, "", true, ResolvedInputKind::VolumeFile, "./mydb");
  checkCase ("mydb", dirVolOnly, dbTxtDir, false, ResolvedInputKind::Vinf, "");   /* #6 ambiguous */
  checkCase ("mydb", dirBothSame, "", true, ResolvedInputKind::Vinf, "./mydb_vinf");
  checkCase ("mydb", regDir, dbTxtDir, true, ResolvedInputKind::Vinf, regDir + "/mydb_vinf");
  checkCase ("mydb", dirNoise, dbTxtDir, true, ResolvedInputKind::Vinf, regDir + "/mydb_vinf"); /* #9 non-vol ignored */
  checkCase ("mydb", dirNoise, "", false, ResolvedInputKind::Vinf, "");                        /* #10 unknown */
  checkCase ("mydb_vinf", dirVinfOnly, dbTxtDir, true, ResolvedInputKind::Vinf, "mydb_vinf");
  checkCase ("./mydb", dirBothSame, dbTxtDir, true, ResolvedInputKind::VolumeFile, "./mydb");
  checkCase ("./mydb_vinf", dirBothSame, dbTxtDir, true, ResolvedInputKind::Vinf, "./mydb_vinf");
  checkCase (base + "/no_such_db", dirEmpty, dbTxtDir, false, ResolvedInputKind::Vinf, "");
  checkCase ("./mydb", dirEmpty, dbTxtDir, false, ResolvedInputKind::Vinf, "");
  checkCase (".", dirEmpty, dbTxtDir, false, ResolvedInputKind::Vinf, "");

  std::fflush (stderr);
  REPRO_CHECK (::dup2 (savedStderr, STDERR_FILENO) >= 0);
  ::close (savedStderr);
  (void) std::system (("rm -rf " + base).c_str ());
  std::printf ("  ok   repro_item2: all 16 resolveInput matrix cases verified\n");
  return 0;
}
