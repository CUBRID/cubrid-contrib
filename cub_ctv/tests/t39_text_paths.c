/* t39 (C): every way text from outside reaches the tool keeps controls out
 * (no server; the test reads itself).
 *   1 a thread name (a thread may name itself anything): sanitized
 *   2 a client string in a transaction descriptor: refused, not shown
 *   3 a CS or pool name in memory: refused */
#include "../src/ctv_tran.c"
#include <pthread.h>
#include <sys/syscall.h>

#define CHECK(c, ...) do { if (!(c)) { printf ("t39 FAIL: " __VA_ARGS__); printf ("\n"); return 1; } } while (0)

static int g_tid, g_go;	/* shared with the named thread: atomic loads and stores */

static void *
named (void *arg)
{
  (void) arg;
  pthread_setname_np (pthread_self (), "\x1b[31mT\x07\xc2\x9b");
  __atomic_store_n (&g_tid, (int) syscall (SYS_gettid), __ATOMIC_SEQ_CST);
  while (!__atomic_load_n (&g_go, __ATOMIC_SEQ_CST))
    {
      usleep (1000);
    }
  return NULL;
}

static int
has_control (const char *s)
{
  const unsigned char *p = (const unsigned char *) s;

  for (; *p; p++)
    {
      if (*p < 0x20 || *p == 0x7f || (p[0] == 0xC2 && p[1] >= 0x80 && p[1] < 0xA0))
	{
	  return 1;
	}
    }
  return 0;
}

int
main (void)
{
  pthread_t th;
  char comm[OS_COMM_LEN], name[64];
  static unsigned char tdes[1024], *arr_p[2];
  static char cs_name[32] = "LOG\x1b[31m";
  static char ok_name[8] = "LOG";
  TRAN_IDENT id;
  int32_t ti = 1, trid = 101, pid = 4242, k;

  CHECK (mem_open (getpid ()) == 0, "cannot read this process");
  /* 1 */
  pthread_create (&th, NULL, named, NULL);
  while (__atomic_load_n (&g_tid, __ATOMIC_SEQ_CST) == 0)
    {
      usleep (1000);
    }
  usleep (20000);
  CHECK (os_task_comm (getpid (), __atomic_load_n (&g_tid, __ATOMIC_SEQ_CST), comm, sizeof (comm)) == 0,
	 "thread name not read");
  CHECK (!has_control (comm), "a thread name with controls shown as is: '%s'", comm);
  __atomic_store_n (&g_go, 1, __ATOMIC_SEQ_CST);
  pthread_join (th, NULL);
  /* 2: slot 1, new ABI strings in the local buffer, the user with an escape */
  {
    const char *s[6] = { "", "A\x1b[2JB", "cub_cas", "cubrid", "host", "10.0.0.5" };
    unsigned char *c = tdes + 128;

    memcpy (tdes + 16, &ti, 4);
    memcpy (tdes + 20, &trid, 4);
    for (k = 0; k < 6; k++)
      {
	uint64_t p = (uint64_t) (uintptr_t) (c + k * SSO_STRIDE + SSO_LOCAL_OFF), n = strlen (s[k]);

	memcpy (c + k * SSO_STRIDE, &p, 8);
	memcpy (c + k * SSO_STRIDE + 8, &n, 8);
	memcpy (c + k * SSO_STRIDE + SSO_LOCAL_OFF, s[k], n + 1);
      }
    memcpy (c + 6 * SSO_STRIDE, &pid, 4);
    arr_p[0] = tdes;
    arr_p[1] = tdes;
    tran_geom.all_tdes = (uint64_t) (uintptr_t) arr_p;
    tran_geom.ntran = 2;
    tran_geom.off_ti = 16;
    tran_geom.has_trid = 1;
    tran_geom.cid_off = 128;
    tran_geom.cid_stride = SSO_STRIDE;
    tran_identity_prefetch ();
    CHECK (tran_identity_cached (1, &id, NULL) != 0 || !has_control (id.user),
	   "a client string with an escape accepted: '%s'", id.user);
  }
  /* 3 */
  CHECK (mem_cstr ((uint64_t) (uintptr_t) cs_name, name, sizeof (name)) != 0, "a CS name with an escape accepted");
  CHECK (mem_cstr ((uint64_t) (uintptr_t) ok_name, name, sizeof (name)) == 0, "a plain CS name refused");
  printf ("t39 PASS (C): thread names sanitized; client strings and CS names with controls refused\n");
  return 0;
}
