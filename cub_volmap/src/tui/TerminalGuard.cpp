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

#include "tui/TerminalGuard.hpp"
#include "core/FormatUtil.hpp"

#include <cstdio>
#include <cstring>
#include <sys/ioctl.h>
#include <unistd.h>

namespace cub_volmap
{
  namespace
  {
    /* Only POSIX async-signal-safe hooks live at file scope. */
    struct termios gSavedTerm;
    struct termios gRawTerm;
    volatile sig_atomic_t gSavedTermOk = 0;
    volatile sig_atomic_t gResized = 0;

    const char kEnterModes[] = "\033]11;#101010\007\033[2J\033[?25l\033[?7l\033[?1000h\033[?1006h";
    const char kLeaveModes[] = "\033[?2026l\033]111\007\033[?1006l\033[?1000l\033[?7h\033[?25h";

    void onWinch (int)
    {
      gResized = 1;
    }

    void onTstp (int)
    {
      if (gSavedTermOk)
	{
	  (void) write (1, kLeaveModes, sizeof (kLeaveModes) - 1);
	  (void) tcsetattr (0, TCSANOW, &gSavedTerm);
	}
      struct sigaction sa{};
      sa.sa_handler = SIG_DFL;
      sigemptyset (&sa.sa_mask);
      (void) sigaction (SIGTSTP, &sa, nullptr);
      sigset_t unblk;
      sigemptyset (&unblk);
      sigaddset (&unblk, SIGTSTP);
      (void) sigprocmask (SIG_UNBLOCK, &unblk, nullptr);
      (void) raise (SIGTSTP);
    }

    void onCont (int)
    {
      if (gSavedTermOk)
	{
	  (void) tcsetattr (0, TCSANOW, &gRawTerm);
	  (void) write (1, kEnterModes, sizeof (kEnterModes) - 1);
	  struct sigaction sa{};
	  sa.sa_handler = onTstp;
	  sigemptyset (&sa.sa_mask);
	  sa.sa_flags = 0;
	  (void) sigaction (SIGTSTP, &sa, nullptr);
	  gResized = 1;
	}
    }

    void onFatalSignal (int sig)
    {
      static const char kRestore[] = "\033[?2026l\033]111\007\033[?1006l\033[?1000l\033[?7h\033[?25h\033[0m\r\n";
      if (gSavedTermOk)
	{
	  (void) write (1, kRestore, sizeof (kRestore) - 1);
	  (void) tcsetattr (0, TCSANOW, &gSavedTerm);
	}
      _exit (128 + sig);
    }
  } // namespace

  TerminalGuard::~TerminalGuard ()
  {
    leave ();
  }

  bool TerminalGuard::enter ()
  {
    if (!isatty (0) || !isatty (fileno (stdout)))
      {
	std::fprintf (stderr, "volmap: -i requires a terminal on stdin and stdout\n");
	return false;
      }
    struct termios oldTerm{};
    if (tcgetattr (0, &oldTerm) != 0)
      {
	std::fprintf (stderr, "volmap: -i cannot read terminal attributes on stdin\n");
	return false;
      }

    frameBuf_.resize (1 << 20);
    std::fflush (stdout);
    std::setvbuf (stdout, frameBuf_.data (), _IOFBF, frameBuf_.size ());

    termOld_ = oldTerm;
    gSavedTerm = termOld_;
    gSavedTermOk = 1;
    (void) std::signal (SIGINT, onFatalSignal);
    (void) std::signal (SIGTERM, onFatalSignal);
    (void) std::signal (SIGHUP, onFatalSignal);
    (void) std::signal (SIGABRT, onFatalSignal);
    struct sigaction sa{};
    sa.sa_handler = onWinch;
    sigemptyset (&sa.sa_mask);
    sa.sa_flags = 0;
    (void) sigaction (SIGWINCH, &sa, nullptr);

    termRaw_ = termOld_;
    termRaw_.c_lflag &= ~(ICANON | ECHO);
    termRaw_.c_cc[VMIN] = 1;
    termRaw_.c_cc[VTIME] = 0;
    gRawTerm = termRaw_;
    tcsetattr (0, TCSANOW, &termRaw_);
    {
      struct sigaction sa{};
      sigemptyset (&sa.sa_mask);
      sa.sa_flags = 0;
      sa.sa_handler = onTstp;
      (void) sigaction (SIGTSTP, &sa, nullptr);
      sa.sa_handler = onCont;
      (void) sigaction (SIGCONT, &sa, nullptr);
    }

    int cols = 80, rows = 40;
    getWindowSize (cols, rows);
    std::printf ("\033[9999;1H");
    for (int r = 0; r < rows; r++)
      {
	std::putchar ('\n');
      }
    std::printf ("\033]11;#101010\007");
    std::printf ("\033[2J\033[?25l\033[?7l\033[?1000h\033[?1006h");
    std::fflush (stdout);
    active_ = true;
    return true;
  }

  void TerminalGuard::leave ()
  {
    if (!active_)
      {
	return;
      }
    std::printf ("\033[?2026l\033]111\007\033[?1006l\033[?1000l\033[?7h\033[?25h\033[9999;1H\r\n");
    std::fflush (stdout);
    std::setvbuf (stdout, nullptr, _IOLBF, 0);
    tcsetattr (0, TCSANOW, &termOld_);
    gSavedTermOk = 0;
    (void) std::signal (SIGINT, SIG_DFL);
    (void) std::signal (SIGTERM, SIG_DFL);
    (void) std::signal (SIGHUP, SIG_DFL);
    (void) std::signal (SIGABRT, SIG_DFL);
    (void) std::signal (SIGWINCH, SIG_DFL);
    (void) std::signal (SIGTSTP, SIG_DFL);
    (void) std::signal (SIGCONT, SIG_DFL);
    active_ = false;
  }

  bool TerminalGuard::consumeResized () noexcept
  {
    if (gResized)
      {
	gResized = 0;
	return true;
      }
    return false;
  }

  bool TerminalGuard::isResized () noexcept
  {
    return gResized != 0;
  }

  void TerminalGuard::getWindowSize (int &cols, int &rows) noexcept
  {
    struct winsize ws;
    if (ioctl (fileno (stdout), TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20 && ws.ws_row >= 10)
      {
	cols = ws.ws_col;
	rows = ws.ws_row;
      }
    else
      {
	cols = 80;
	rows = 24;
      }
  }

  void TerminalGuard::rowSync (int rowDone)
  {
    std::fflush (stdout);
    if ((rowDone & 3) == 3)
      {
	tcdrain (fileno (stdout));
      }
  }

  void SgrCellPrinter::putCell (const char *cr, bool atCursor, bool cursorBorder)
  {
    const char *g = std::strrchr (cr, 'm');
    g = (g != nullptr) ? (g + 1) : cr;
    const size_t plen = static_cast<size_t> (g - cr);
    if (atCursor)
      {
	std::fputs ("\033[0m", stdout);
	if (cursorBorder)
	  {
	    if (plen > 0)
	      {
		std::fwrite (cr, 1, plen, stdout);
	      }
	    std::fputs ("\033[1;4;97m", stdout);
	  }
	else
	  {
	    std::fputs (ansi::kCursorSgr, stdout);
	  }
	std::fputs (g, stdout);
	std::fputs ("\033[0m", stdout);
	reset ();
	return;
      }
    if (plen < sizeof (lastSgr_) && lastSgr_[plen] == '\0' && std::memcmp (cr, lastSgr_, plen) == 0)
      {
	std::fputs (g, stdout);
	return;
      }
    std::fputs (cr, stdout);
    if (plen < sizeof (lastSgr_))
      {
	std::memcpy (lastSgr_, cr, plen);
	lastSgr_[plen] = '\0';
      }
    else
      {
	reset ();
      }
  }

  void BoxChrome::clearRect (int x0, int y, int w, int rows)
  {
    for (int r = 0; r < rows; r++)
      {
	std::printf ("\033[0m\033[%d;%dH%*s", y + r, x0, w, "");
      }
  }

  void BoxChrome::drawBoxTop (int x0, int y, int w, const char *title, bool hot, const char *rtitle, bool asciiFrame)
  {
    const char *B = "\033[38;5;240m";
    int tmax = w - 6;
    if (tmax < 1)
      {
	tmax = 1;
      }
    char tbuf[192];
    std::snprintf (tbuf, sizeof (tbuf), "%s", title != nullptr ? title : "");
    int tl = DisplayWidth::clip (tbuf, tmax);
    tbuf[tl] = '\0';
    tl = DisplayWidth::measure (tbuf);

    std::printf ("\033[0m\033[%d;%dH%s%s%s%s %s %s%s", y, x0, B,
		 glyph (asciiFrame, "\xe2\x95\xad", "+"),
		 glyph (asciiFrame, "\xe2\x94\xa4", "["),
		 hot ? "\033[1;36m" : "\033[38;5;250m", tbuf, B,
		 glyph (asciiFrame, "\xe2\x94\x9c", "]"));

    int used = 1 + 4 + tl;
    const int rl = (rtitle != nullptr && rtitle[0] != '\0') ? static_cast<int> (std::strlen (rtitle)) : 0;
    if (rl > 0 && used + rl + 4 <= w - 1)
      {
	for (int dash = w - 1 - used - (rl + 4); dash > 0; dash--, used++)
	  {
	    std::fputs (glyph (asciiFrame, "\xe2\x94\x80", "-"), stdout);
	  }
	std::printf ("%s\033[38;5;245m %s %s%s",
		     glyph (asciiFrame, "\xe2\x94\xa4", "["), rtitle, B,
		     glyph (asciiFrame, "\xe2\x94\x9c", "]"));
	used += rl + 4;
      }
    for (; used < w - 1; used++)
      {
	std::fputs (glyph (asciiFrame, "\xe2\x94\x80", "-"), stdout);
      }
    std::fputs (glyph (asciiFrame, "\xe2\x95\xae", "+"), stdout);
  }

  void BoxChrome::drawBoxBottom (int x0, int y, int w, bool asciiFrame)
  {
    std::printf ("\033[0m\033[%d;%dH\033[38;5;240m%s", y, x0, glyph (asciiFrame, "\xe2\x95\xb0", "+"));
    for (int i = 0; i < w - 2; i++)
      {
	std::fputs (glyph (asciiFrame, "\xe2\x94\x80", "-"), stdout);
      }
    std::printf ("%s\033[0m", glyph (asciiFrame, "\xe2\x95\xaf", "+"));
    std::fflush (stdout);
  }

  void BoxChrome::drawRow (int x0, int y, int w, const char *body, bool asciiFrame)
  {
    const char *B = "\033[38;5;240m";
    std::printf ("\033[0m\033[%d;%dH%s%s\033[0m ", y, x0, B, glyph (asciiFrame, "\xe2\x94\x82", "|"));
    DisplayWidth::putPadded (body != nullptr ? body : "", w - 4);
    std::printf ("\033[0m %s%s", B, glyph (asciiFrame, "\xe2\x94\x82", "|"));
  }

  void BoxChrome::drawRowOpen (int x0, int y, bool asciiFrame)
  {
    std::printf ("\033[0m\033[%d;%dH\033[38;5;240m%s\033[0m ", y, x0, glyph (asciiFrame, "\xe2\x94\x82", "|"));
  }

  void BoxChrome::drawRowClose (int pad, bool asciiFrame)
  {
    std::printf ("\033[0m%*s \033[38;5;240m%s", (pad > 0) ? pad : 0, "", glyph (asciiFrame, "\xe2\x94\x82", "|"));
  }
} // namespace cub_volmap
