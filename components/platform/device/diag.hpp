#pragma once
// Internal RAM diagnostics: about 78 KB of internal RAM once went missing over an afternoon
// and no code path in this repo explains it. These lines go to the serial log and, with the log on, to the card, so
// a day of real use shows where it goes:
// - diag_mark() / diag_check() around each network session and each sleep: "diag: <what>: internal free A -> B".
// - diag_poll() from the UI loop: every 10 minutes a line, and a dump whenever internal RAM with the radio idle
//   falls another 8 KB below the best seen.
// - A dump lists the tasks (stack base, internal or PSRAM, stack left) and every used internal block of 2 KB or more
//   (address, size, and the task whose stack it is): two dumps side by side show what stayed.
// - Console: `mem` dumps now.
// Version 2: a day of logs showed the loss in hundreds of small blocks (malloc of 16 B or less stays
// internal). Each mark remembers the small blocks; its check says how many are new, by size, and prints samples of
// them (6 words and the text) when 64 or more are new, as a dump always does. Heap walks run only in the UI loop
// while the panel is idle: a walk holds the heap lock with interrupts off, and two dumps during a refresh made the
// LCD stream underrun.
namespace plat {
void diag_mark(const char *what);  // `what`: a string literal
void diag_check(const char *what); // the same literal as its diag_mark(); dumps when 8 KB or more stayed taken
void diag_poll();                  // UI loop
void diag_dump(const char *why);   // served by the next diag_poll()
} // namespace plat
