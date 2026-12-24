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

#ifndef CUB_VOLMAP_TUI_TERMINAL_GUARD_HPP_
#define CUB_VOLMAP_TUI_TERMINAL_GUARD_HPP_

#include <csignal>
#include <termios.h>
#include <vector>

namespace cub_volmap
{
  /* RAII terminal session: raw mode, 1MB full stdout buffering, SGR mouse 1006h,
   * OSC 11/111 dark background, cursor hide, autowrap off, signal & SIGWINCH handling. */
  class TerminalGuard
  {
    public:
      TerminalGuard () = default;
      ~TerminalGuard ();

      TerminalGuard (const TerminalGuard &) = delete;
      TerminalGuard &operator= (const TerminalGuard &) = delete;

      bool enter ();
      void leave ();

      const struct termios &rawMode () const noexcept { return termRaw_; }
      static bool consumeResized () noexcept;
      static bool isResized () noexcept;
      static void getWindowSize (int &cols, int &rows) noexcept;
      static void rowSync (int rowDone);

    private:
      bool active_ = false;
      struct termios termOld_{};
      struct termios termRaw_{};
      std::vector<char> frameBuf_;
  };

  /* SGR run-length compressor for map cell output (eliminates global last-SGR state). */
  class SgrCellPrinter
  {
    public:
      void reset () noexcept { lastSgr_[0] = '\0'; }
      void putCell (const char *cr, bool atCursor, bool cursorBorder = false);

    private:
      char lastSgr_[28] = "";
  };

  /* Shared TUI chrome primitives (borders, row clear, ASCII/Unicode glyph switch). */
  class BoxChrome
  {
    public:
      static const char *glyph (bool asciiFrame, const char *utf8, const char *ascii) noexcept
      {
	return asciiFrame ? ascii : utf8;
      }

      static void clearRect (int x0, int y, int w, int rows);
      static void drawBoxTop (int x0, int y, int w, const char *title, bool hot, const char *rtitle, bool asciiFrame);
      static void drawBoxBottom (int x0, int y, int w, bool asciiFrame);
      static void drawRow (int x0, int y, int w, const char *body, bool asciiFrame);
      static void drawRowOpen (int x0, int y, bool asciiFrame);
      static void drawRowClose (int pad, bool asciiFrame);
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_TUI_TERMINAL_GUARD_HPP_
