#pragma once
// What the port asks of the PS5 when it is an installed title (build.sh -t title) instead of a payload (title.cpp). A
// title has little ordinary memory; the guest's memory and the stacks come from direct memory
#include <pthread.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace title {

// the guest's 4 GB of addresses, nothing mapped but the console's memory in both physical windows; null on failure
uint8_t* ReserveGuest(uint32_t window_a, uint32_t window_b, uint32_t window_size);
// 16 KB pages of it, which keep what they held
bool MapGuest(uint64_t from, uint64_t to);
void UnmapGuest(uint64_t from, uint64_t to);

// memory for a stack with an unmapped page below it, null when there is none
void* NewStack(size_t size);
// a detached thread on such a stack, which the next thread reuses once this one has ended
bool StartThread(void* (*fn)(void*), void* arg);

// where the NewStack stack holding this address ends, 0 when it is on none; safe in a signal handler
uintptr_t StackEnd(uintptr_t at);
// the threads StartThread made that still run
std::vector<pthread_t> Threads();

void Start();  // before anything else in main
void Share(const std::string& dir);  // lets another program, the FTP server, read and change what is in a folder
[[noreturn]] void Quit();     // a title that exits crashes: the shell has to close it
[[noreturn]] void Restart();  // the same title again, in a new process

}  // namespace title
