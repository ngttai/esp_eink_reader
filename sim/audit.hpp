// Text layout check: overlapping texts, text outside its box or the screen, text crossing a rule, cut text.
#pragma once

#include <set>
#include <string>

namespace audit {
// Check what is on screen now and print each new problem once.
void screen(const char *name);
int problems();
} // namespace audit
