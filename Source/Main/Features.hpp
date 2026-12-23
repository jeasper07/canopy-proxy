#pragma once

#include <atomic>
#include <cstdint>


/* /proxy opens by itself once, shortly after the first world is entered.
   0 = not due; set by OnSpawn (local), shown by the network loop. */
inline std::atomic<std::uint64_t> g_welcomeDueMs{ 0 };
inline std::atomic<bool> g_welcomeDone{ false };

struct _ENetPeer;
/* Opens /proxy (defined in Network/Handler.cpp, where the UI lives). */
void ShowWelcomeMenu(struct _ENetPeer* CLIENT);
