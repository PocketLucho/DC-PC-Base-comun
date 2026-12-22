// NAOMI recompilation base: the game's option values (Settings > Game), set by the program, and
// the title being played (games with several).
#include "vnba_game.h"

namespace vnba::game {
namespace {
int values[32];
int title;
bool initialized;
void init()
{
	if (initialized) return;
	initialized = true;
	const Profile& p = profile();
	for (int i = 0; i < p.optionCount && i < 32; i++)
		values[i] = p.options[i].defaultValue;
}
} // namespace

int option(int index)
{
	init();
	return index >= 0 && index < 32 ? values[index] : 0;
}

void setOption(int index, int value)
{
	init();
	if (index >= 0 && index < 32)
		values[index] = value;
}

int titleIndex() { return title; }
void setTitleIndex(int index) { title = index; initialized = false; }

} // namespace vnba::game
