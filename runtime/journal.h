// The file game.log. In the debug mode of the launcher every line goes there at once. Without it the last lines are only kept, and the file is
// written when something goes wrong: the game stops or crashes. So what it holds is always about the last run that had something to say.
#pragma once

void journal_open(const char *path, bool debug);
void journal_line(const char *line);
void journal_keep();            // something went wrong: from now on as in the debug mode, beginning with the lines that were kept
bool journal_debug();
