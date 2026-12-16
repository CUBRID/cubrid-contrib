/*
 * Copyright 2008 Search Solution Corporation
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
 *
 */

/*
 * live sampler - the per-sample counts of a window (LIVE_WIN): occupancy, waits, activity, queue walks, OS states
 */

#include "ctv.h"

/* a live window: fixed per-CS arrays, the raw array image sized by stride */
LIVE_WIN *
live_win_new (int count, int stride, int hz, unsigned seed)
{
  LIVE_WIN *w = calloc (1, sizeof (LIVE_WIN));

  if (w == NULL || (w->blob = malloc ((size_t) stride * count)) == NULL)
    {
      die ("out of memory", "메모리 부족", NULL);
    }
  live_os_pace (w, hz, seed);
  return w;
}

/* procfs states are read on one sample of every block of os_every (50 ms
 * worth at hz), its place drawn anew for each block: every sample is as
 * likely to be read as any other, wherever in a hold it falls */
int
os_block_samples (int hz)
{
  int n = (int) (OS_SAMPLE_MIN_S * hz + 0.999);

  return n < 1 ? 1 : n;
}

/* the fewest samples of a window OS_MIN_READS readings can fall in: the
 * last sample of a block, whole blocks between, the first of another */
int
os_min_samples (int hz)
{
  return (OS_MIN_READS - 2) * os_block_samples (hz) + 2;
}

void
live_os_pace (LIVE_WIN * w, int hz, unsigned seed)
{
  w->os_every = os_block_samples (hz);
  w->os_in = 0;
  w->os_rng = seed != 0 ? seed : 1;
}

/* this sample's turn in its reading block (blocks run on across windows) */
static void
os_block_step (LIVE_WIN * w)
{
  if (w->os_in == 0)
    {
      uint32_t x = w->os_rng;

      x ^= x << 13;
      x ^= x >> 17;
      x ^= x << 5;
      w->os_rng = x;
      w->os_at = (int) (((uint64_t) x * (uint32_t) w->os_every) >> 32);
    }
  w->os_pick = w->os_in == w->os_at;
  w->os_in = (w->os_in + 1) % w->os_every;
}

void
live_win_free (LIVE_WIN * w)
{
  free (w->blob);
  free (w);
}

void
live_win_reset (LIVE_WIN * w, int count)
{
  int i;

  win_stats_clear (&w->st);
  for (i = 0; i < count; i++)
    {
      w->wq_last[i] = 0;
      w->ch_n[i] = 0;
      w->own_last[i] = 0;
      w->own_slot[i] = -1;
    }
  memset (w->act_ix, 0, sizeof (w->act_ix));
  w->nos = w->nrd = 0;
  if (!w->no_disk)
    {
      view_disk_begin (w);
    }
}

/* the (slot k, CS cs) entry of the window, taken (with the thread's name)
 * when new; NULL when the table is full */
static OS_THR *
os_entry (LIVE_WIN * w, int k, int cs, int tid)
{
  OS_THR *o;
  int j;

  for (j = 0; j < w->nos; j++)
    {
      if (w->os[j].slot == k && w->os[j].cs == cs)
	{
	  return &w->os[j];
	}
    }
  if (w->nos >= OS_MAX)
    {
      return NULL;
    }
  o = &w->os[w->nos++];
  memset (o, 0, sizeof (*o));
  o->slot = k;
  o->cs = cs;
  o->tid = tid;
  (void) os_task_comm (target_pid, tid, o->comm, sizeof (o->comm));
  return o;
}

/* the procfs reading of slot k in this window, taken when new; NULL when
 * the table is full */
static OS_RD *
os_reading (LIVE_WIN * w, int k)
{
  OS_RD *rd;
  int j;

  for (j = 0; j < w->nrd; j++)
    {
      if (w->rd[j].slot == k)
	{
	  return &w->rd[j];
	}
    }
  if (w->nrd >= OS_RD_MAX)
    {
      return NULL;
    }
  rd = &w->rd[w->nrd++];
  memset (rd, 0, sizeof (*rd));
  rd->slot = k;
  rd->seq = -1;
  return rd;
}

/* count the reading rd on the entry o */
static void
os_count (OS_THR * o, const OS_RD * rd)
{
  double ms;

  if (o->samples == 0)
    {
      o->ticks0 = rd->ticks;
      o->t_first = rd->t;
    }
  o->t_last = rd->t;
  o->ticks1 = rd->ticks;
  ms = (rd->t - o->t_first) * 1000.0 + 0.5;
  o->span_ms = ms < INT_MAX ? (int) ms : INT_MAX;	/* the tool stopped 24.8 days */
  o->samples++;
  if (rd->st == 'R')
    {
      o->run++;
    }
  else if (rd->st == 'D')
    {
      o->dsk++;
    }
  else
    {
      o->oth++;
    }
}

/* the thread in slot k (thread id owner) holds CS cs in this sample: if the
 * sample is the one drawn in its block, procfs is read once for the thread
 * and the state counted on the (thread, CS) entry, so a CS's figures never
 * mix in what its holder did under another CS.  The array image is older
 * than the procfs read: the CS's owner word is read again after it, and a
 * reading whose hold is over by then (another owner, or the word not
 * readable) counts nowhere - it would be the state after the release */
static void
os_sample (LIVE_WIN * w, const CS_LAYOUT * lo, int k, int cs, uint64_t owner)
{
  OS_THR *o;
  OS_RD *rd;
  uint64_t now;
  int tid = thr_tid_of (k);

  if (tid <= 0)
    {
      return;
    }
  o = os_entry (w, k, cs, tid);
  if (o == NULL)
    {
      return;
    }
  if (o->tid != tid)
    {
#ifdef CTV_VERIFY
      fprintf (stderr, "VERIFY os-tid %.3f slot=%d cs=%d first=%d now=%d\n", mono_s (), k, cs, o->tid, tid);
#endif
      /* the slot went to another thread within the window (a worker that
       * ended, its entry taken again): its state is not this entry's */
      return;
    }
  if (!w->os_pick)
    {
      return;			/* the entry keeps the name */
    }
  rd = os_reading (w, k);
  if (rd == NULL)
    {
      return;
    }
  /* read once a sample for the thread: every CS it holds in this sample
   * shares the reading, or (a failing read) none of them counts */
  if (rd->seq != w->st.samples)
    {
      rd->seq = w->st.samples;
      rd->t = mono_s ();
      rd->ok = os_task_state (target_pid, tid, &rd->st, &rd->ticks) == 0;
    }
  if (!rd->ok)
    {
      return;
    }
  if (cs_owner_now (w->cs_base, lo, cs, &now) != 0 || now != owner)
    {
      return;
    }
  os_count (o, rd);
}

/* client pid of a tran's slot, read at most every OS_SAMPLE_MIN_S: a slot
 * that changes hands in the window keeps each client's sightings apart */
static int
client_pid (int tran)
{
  static int *pid = NULL;
  static double *at = NULL;
  static int n = 0;
  double t;

  if (tran < 1 || tran_geom.ntran <= 0)
    {
      return -1;
    }
  if (n != tran_geom.ntran)
    {
      free (pid);
      free (at);
      n = tran_geom.ntran;
      pid = malloc ((size_t) n * sizeof (int));
      at = calloc ((size_t) n, sizeof (double));
      if (pid == NULL || at == NULL)
	{
	  free (pid);
	  free (at);
	  pid = NULL;
	  at = NULL;
	  n = 0;
	  return -1;
	}
    }
  if (tran >= n)
    {
      return -1;
    }
  t = mono_s ();
  if (at[tran] == 0.0 || t - at[tran] >= OS_SAMPLE_MIN_S)
    {
      pid[tran] = tran_client_pid (tran);
      at[tran] = t;
    }
  return pid[tran];
}

/* count one sighting of tran (client pid cpid) holding / waiting for CS cs */
static void
act_add (LIVE_WIN * w, int cs, int kind, int tran, int thr, int cpid)
{
  /* engine threads (tran 0) and unknown trans (-1) are kept apart by
   * thread: the verdict names the one that held most.  A client tran is one
   * activity even when several of its threads (parallel query workers) wait
   * together: counted once a sample */
  int key_thr = tran <= 0 ? thr : -1;
  unsigned h = ((unsigned) cs * 31u + (unsigned) kind * 7u
		+ (unsigned) tran * 2654435761u + (unsigned) (key_thr + 1) * 40503u
		+ (unsigned) (cpid + 1) * 97u) & (ACT_HASH - 1);

  /* open addressing over act[]: slot = index + 1, 0 = empty */
  for (; w->act_ix[h] != 0; h = (h + 1) & (ACT_HASH - 1))
    {
      int k = w->act_ix[h] - 1;
      ACT *a = &w->st.act[k];

      if (a->cs == cs && a->kind == kind && a->tran == tran && a->cpid == cpid
	  && (tran > 0 || a->thr == key_thr))
	{
	  if (w->act_last[k] != w->st.samples)
	    {
	      w->act_last[k] = w->st.samples;
	      a->samples++;
	    }
	  if (a->thr < 0)
	    {
	      a->thr = thr;
	    }
	  return;
	}
    }
  /* waiters cannot fill the reserve: a holder seen late is still kept */
  if (w->st.nact < (kind == ACT_HELD ? ACT_MAX : ACT_MAX - ACT_HELD_RESERVE))
    {
      ACT *a = &w->st.act[w->st.nact++];

      a->cs = cs;
      a->kind = kind;
      a->tran = tran;
      a->thr = thr;
      a->samples = 1;
      a->cpid = cpid;
      w->act_last[w->st.nact - 1] = w->st.samples;
      w->act_ix[h] = (unsigned short) w->st.nact;
    }
  else
    {
      w->st.act_dropped++;
    }
}

/* one sample: occupancy / waiter presence and the writer's tran index */

#ifdef CTV_VERIFY
static int verify_regen[MAX_CS];	/* the next lookup of CS i follows a table rebuild */
#endif

/* the thread tables were rebuilt: an owner not found before may be known
 * now, and a thread id used again may be in another slot */
static void
live_gen_check (LIVE_WIN * w, const CS_LAYOUT * lo)
{
  int i;

  if (w->own_gen == thr_cache_gen ())
    {
      return;
    }
  w->own_gen = thr_cache_gen ();
#ifdef CTV_VERIFY
  fprintf (stderr, "VERIFY thr-gen %.3f gen=%u\n", mono_s (), w->own_gen);
#endif
  for (i = 0; i < lo->count; i++)
    {
      w->own_last[i] = 0;
#ifdef CTV_VERIFY
      verify_regen[i] = 1;
#endif
    }
}

/* slot of CS i's owner, looked up once per distinct owner tid; -1 when not
 * known (a torn sample may still read owner 0) */
static int
live_owner_slot (LIVE_WIN * w, int i, uint64_t owner)
{
  if (owner == 0)
    {
      return -1;
    }
  if (owner != w->own_last[i])
    {
#ifdef CTV_VERIFY
      int was = w->own_slot[i];
      uint64_t was_owner = w->own_last[i];
#endif
      w->own_last[i] = owner;
      w->own_slot[i] = thr_index_of_tid_mem (owner);
      if (w->own_slot[i] >= 0 && !thr_slot_is (w->own_slot[i], owner))
	{
	  w->own_slot[i] = -1;	/* a pthread id given again: not known until the rebuild */
	}
#ifdef CTV_VERIFY
      if (verify_regen[i] && was_owner == 0)
	{
	  /* looked up again because the tables were rebuilt */
	  fprintf (stderr, "VERIFY owner %.3f cs=%d owner=%llx slot %d->%d (tables rebuilt)\n",
		   mono_s (), i, (unsigned long long) owner, was, w->own_slot[i]);
	}
      else if (w->own_slot[i] < 0)
	{
	  fprintf (stderr, "VERIFY owner %.3f cs=%d owner=%llx slot unknown\n", mono_s (), i,
		   (unsigned long long) owner);
	}
      verify_regen[i] = 0;
#endif
    }
  return w->own_slot[i];
}

/* CS i is held by tran (owner): the window's holder, its activity and the
 * holder thread's OS state */
static void
live_held (LIVE_WIN * w, const CS_LAYOUT * lo, int i, int32_t tran, uint64_t owner)
{
  int k, cpid = client_pid (tran);

  /* prefer a client tran (>=1) over the system tran (0) */
  if (tran >= 1 || (tran == 0 && w->st.seen_tran[i] < 0))
    {
      w->st.seen_tran[i] = tran;
      w->st.seen_cpid[i] = cpid;
      w->st.seen_owner[i] = owner;
    }
  k = live_owner_slot (w, i, owner);
  act_add (w, i, ACT_HELD, tran, k, cpid);
  if (k >= 0)
    {
      os_sample (w, lo, k, i, owner);
    }
}

/* walk CS i's queue from head (head2 behind it) into ch_*; field = the CS
 * field head came from, checked when the head is new */
static void
live_walk_queue (LIVE_WIN * w, const CS_LAYOUT * lo, int i, uint64_t head,
		 uint64_t head2, int field, int fresh)
{
  int q;
  /* a new head is checked against the CS field it came from */
  uint64_t at = w->cs_base + (uint64_t) i * (uint64_t) lo->stride
    + (uint64_t) field;

  w->ch_n[i] = thr_waiters_mem2 (head, head2,
				 w->ch_slot[i], w->ch_tran[i],
				 THR_WAITERS_MAX, fresh ? at : 0);
  /* a queue is served from its head only: a head served while the walk ran
   * may wait on another CS by now - the chain is kept only if the heads are
   * still the ones walked from */
  if (w->ch_n[i] > 0)
    {
      uint64_t now1, now2;

      if (cs_queues_now (w->cs_base, lo, i, &now1, &now2) != 0
	  || now1 != head || now2 != head2)
	{
	  w->ch_n[i] = 0;
	}
    }
  for (q = 0; q < w->ch_n[i]; q++)
    {
      w->ch_cpid[i][q] = client_pid (w->ch_tran[i][q]);
    }
  /* a head not walked (throttled, or no hop accepted) is retried at the
   * next chance */
  w->wq_last[i] = w->ch_n[i] > 0 ? head : 0;
  if ((w->st.seen_wq[i] == 0 || w->st.seen_wq[i] == head) && w->ch_n[i] > 0)
    {
      /* the window's first queue, kept for display */
      w->st.seen_wq[i] = head;
      w->st.seen_n[i] = w->ch_n[i];
      memcpy (w->st.seen_slot[i], w->ch_slot[i],
	      (size_t) w->ch_n[i] * sizeof (int));
      memcpy (w->st.seen_tran_of[i], w->ch_tran[i],
	      (size_t) w->ch_n[i] * sizeof (int));
      memcpy (w->st.seen_cpid_of[i], w->ch_cpid[i],
	      (size_t) w->ch_n[i] * sizeof (int));
    }
}

/* CS i has waiters: count them, and charge the queue of its current head */
static void
live_waiters (LIVE_WIN * w, const CS_LAYOUT * lo, int i)
{
  uint64_t head2;
  int field;
  uint64_t head = cs_wait_queues (w->blob, lo, i, &head2, &field);
  int q, fresh;
  double t;

  w->st.wai[i]++;
  if (head == 0)
    {
      w->wq_last[i] = 0;	/* a later head is resolved afresh */
      return;
    }
  /* the queue (slots and the trans they wait for, read now - a served worker
   * takes other work): a new head at most 20 times a second per CS, the
   * same head again every CHAIN_REWALK_S (a stall's tail grows) */
  fresh = head != w->wq_last[i];
  t = mono_s ();
  if (every (&w->ch_walked[i], t, fresh ? OS_SAMPLE_MIN_S : CHAIN_REWALK_S))
    {
      live_walk_queue (w, lo, i, head, head2, field, fresh);
    }
  /* only the chain of the current head is charged */
  for (q = 0; head == w->wq_last[i] && q < w->ch_n[i]; q++)
    {
      act_add (w, i, ACT_WAIT, w->ch_tran[i][q], w->ch_slot[i][q],
	       w->ch_cpid[i][q]);
    }
}

void
live_accumulate (LIVE_WIN * w, const CS_LAYOUT * lo)
{
  int i;

  live_gen_check (w, lo);
  os_block_step (w);
  for (i = 0; i < lo->count; i++)
    {
      int32_t rwlock, tran;
      uint32_t wr, ww;

      size_t off = (size_t) i * lo->stride;
      uint64_t owner;
      int held;

      cs_decode_raw (w->blob, lo, i, &rwlock, &wr, &ww, &tran);
      owner = rd_u64 (w->blob, off + lo->off_owner);
      held = cs_held (rwlock, owner);	/* a writer, or its owner demoted */
      if (rwlock != 0)
	{
	  w->st.occ[i]++;
	}
      /* a holder without a transaction (tran -1) is an engine thread:
       * counted like the system tran */
      if (held && tran < 0)
	{
	  tran = 0;
	}
      if (held)
	{
	  live_held (w, lo, i, tran, owner);
	}
      if (wr != 0 || ww != 0)
	{
	  live_waiters (w, lo, i);
	}
      else
	{
	  w->wq_last[i] = 0;
	}
    }
  w->st.samples++;
}
