#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

struct X86FuncMapping;

// The console closes a title that crashes without a word: this writes what happened into the log's folder first
namespace crash {

// a fault makes <file>, which names the game's own functions; funcs ends with a null host
void Install(const std::string& file, const X86FuncMapping* funcs);
void ThreadStack();   // a stack of its own for this thread's faults, so that one of its stack running out is written too
// each frame's draws: a loading screen, few draws after a time of many, that lasts over 40 seconds makes <log>_stuck.txt.
// It lists what every thread of the game is doing, as Stuck does when it is called
void Frame(uint32_t draws);
void Watch();         // once a second, on a thread that is not the game's
void Stuck();
void Memory();        // a line in the log: what the title's own allocations hold

}  // namespace crash
