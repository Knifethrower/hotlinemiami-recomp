/* Steam API for the Steam Linux build, offline: SteamAPI_Init succeeds, stats requests succeed, achievements read as
 * not earned and are dropped, leaderboards never answer (their call results never fire). The game calls the
 * interfaces through vtables, so each one is a guest object whose vtable holds fake guest addresses of host stubs.
 * Slots the game uses (ISteamUserStats, declaration order): 0x00 RequestCurrentStats, 0x04 GetStat(int),
 * 0x0c SetStat(int), 0x18 GetAchievement, 0x1c SetAchievement, 0x28 StoreStats, 0x5c FindLeaderboard,
 * 0x60 GetLeaderboardName, 0x64 GetLeaderboardEntryCount, 0x70 DownloadLeaderboardEntries,
 * 0x7c UploadLeaderboardScore; ISteamFriends 0x00 GetPersonaName; ISteamUser 0x08 GetSteamID;
 * ISteamClient 0x54 SetWarningMessageHook. The GOG build has none of these imports. */
#include "rt.h"
#include <pthread.h>

#define SLOTS 64

static HM_FN(ret0) { (void)esp; (void)eax; (void)ecx; (void)edx; RET64(0); }
static HM_FN(ret1) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(1); }
/* bool GetStat(this, name, int32 *) / GetAchievement(this, name, bool *): available, zero / not earned */
static HM_FN(get_int) { (void)eax; (void)ecx; (void)edx; if (ARG(2)) L32(ARG(2)) = 0; RET32(1); }
static HM_FN(get_bool) { (void)eax; (void)ecx; (void)edx; if (ARG(2)) L8(ARG(2)) = 0; RET32(1); }
static u32 str_player, str_empty;
static HM_FN(persona) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(str_player); }
static HM_FN(lb_name) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(str_empty); }
/* CSteamID GetSteamID(this): returned through a hidden pointer (first argument), callee pops it */
static HM_FN(steam_id) { (void)eax; (void)ecx; (void)edx; L32(ARG(0)) = 0; L32(ARG(0) + 4) = 0; RETSRET(ARG(0)); }

enum { CLIENT, USER, FRIENDS, STATS, NIFACE };
static u32 iface[NIFACE];
static pthread_once_t once = PTHREAD_ONCE_INIT;

static u32 make(HmFn special_fn[SLOTS]) {
  u32 vt = hm_malloc(4 * SLOTS), obj = hm_malloc(16);
  for (int i = 0; i < SLOTS; i++) L32(vt + 4 * i) = hm_fake_addr(special_fn[i] ? special_fn[i] : ret0);
  L32(obj) = vt;
  return obj;
}

static void init(void) {
  str_player = hm_strdup("Player");
  str_empty = hm_strdup("");
  HmFn s[SLOTS] = { 0 };
  iface[CLIENT] = make(s);
  s[0x08 / 4] = steam_id;
  iface[USER] = make(s);
  s[0x08 / 4] = 0; s[0x00 / 4] = persona;
  iface[FRIENDS] = make(s);
  s[0x00 / 4] = ret1; s[0x04 / 4] = get_int; s[0x18 / 4] = get_bool; s[0x1c / 4] = ret1; s[0x28 / 4] = ret1;
  s[0x0c / 4] = ret1; s[0x60 / 4] = lb_name;
  iface[STATS] = make(s);
}
static u32 get(int i) { pthread_once(&once, init); return iface[i]; }

HM_FN(I_SteamAPI_Init) { (void)esp; (void)eax; (void)ecx; (void)edx; pthread_once(&once, init); RET32(1); }
HM_FN(I_SteamAPI_RunCallbacks) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(0); }
HM_FN(I_SteamAPI_Shutdown) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(0); }
HM_FN(I_SteamAPI_RegisterCallResult) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(0); }
HM_FN(I_SteamAPI_UnregisterCallResult) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(0); }
HM_FN(I_SteamClient) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(get(CLIENT)); }
HM_FN(I_SteamUser) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(get(USER)); }
HM_FN(I_SteamFriends) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(get(FRIENDS)); }
HM_FN(I_SteamUserStats) { (void)esp; (void)eax; (void)ecx; (void)edx; RET32(get(STATS)); }
