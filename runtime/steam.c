/* Steam API stand-in for the Steam Linux build. It is not a Steam emulator: there is no user, no achievement, no
 * leaderboard and no ownership answer, and the game asks for no ownership check. The game's Steam build exits unless
 * SteamAPI_Init and ISteamUserStats::RequestCurrentStats return true, so those two do. Every other call returns
 * nothing (0 / false): stats and achievements fail, the player name is empty, leaderboard requests never answer, so
 * the calls that depend on an answer (SteamUser, leaderboard names and entries) are never reached.
 * The game calls the interfaces through vtables, so each is a guest object whose vtable holds fake guest addresses
 * of host functions. The GOG build has none of these imports. */
#include "rt.h"
#include <pthread.h>

#define SLOTS 64

static HM_FN(ret0) { (void)esp; (void)eax; (void)ecx; (void)edx; RET64(0); }
static HM_FN(ret1) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(1); }
static u32 str_empty;
static HM_FN(empty_name) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(str_empty); }

static u32 stats, friends, none;
static pthread_once_t once = PTHREAD_ONCE_INIT;

/* An interface whose first method is `first`; all the others return 0 */
static u32 make(HmFn first) {
  u32 vt = hm_malloc(4 * SLOTS), obj = hm_malloc(16);
  for (int i = 0; i < SLOTS; i++) L32(vt + 4 * i) = hm_fake_addr(i ? ret0 : first);
  L32(obj) = vt;
  return obj;
}

static void init(void) {
  str_empty = hm_strdup("");
  stats = make(ret1);          /* RequestCurrentStats */
  friends = make(empty_name);  /* GetPersonaName: the game makes a string of it, so not NULL */
  none = make(ret0);
}
static u32 get(u32 *iface) { pthread_once(&once, init); return *iface; }

HM_FN(I_SteamAPI_Init) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(1); }
HM_FN(I_SteamAPI_RunCallbacks) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(0); }
HM_FN(I_SteamAPI_Shutdown) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(0); }
HM_FN(I_SteamAPI_RegisterCallResult) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(0); }
HM_FN(I_SteamAPI_UnregisterCallResult) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(0); }
HM_FN(I_SteamClient) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(get(&none)); }
HM_FN(I_SteamUser) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(get(&none)); }
HM_FN(I_SteamFriends) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(get(&friends)); }
HM_FN(I_SteamUserStats) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(get(&stats)); }
