// init.cpp - CInit startup routines + the process signal handler (reconstructed
// from XKICK_Game1: InitMemory @080742ac, main @080ba0c4). Signal handling is the
// one genuinely platform-specific spot, quarantined behind _WIN32; the rest is
// portable.
#include "Main.h"
#include "HackShield.h"
#include "LogManager.h"
#include <cstdio>
#include <cstring>
#include <csignal>
#include <cstdlib>

// Defined in kicks_common util.cpp: clean SIGINT shutdown banner + exit(0).
// AhnHS anti-hack server handle (HackShield.h declares it extern "defined in init.cpp").
AHNHS_SERVER_HANDLE g_hServer = 0;

// SVN revision shown in the InitLogo banner (XKICK_Game1 CInit::InitLogo @08074212).
#define GAME_SVN_REVISION 2559

// ---------------------------------------------------------------------------
// ExitMessage @08074694 - broadcast the operator-shutdown notice to every
// connected player (CSCSendMessage, cmd 0x1389, chat kind 7, sender "GM").
// The message text is the original EUC-KR literal from the ELF
// ("The server has been shut down by the operator."). Does NOT exit: the
// SignalKill caller falls through to the emergency save afterwards.
// ---------------------------------------------------------------------------
void ExitMessage()
{
    CSCSendMessage pkt;                                   // cmd CM_SEND_MESSAGE, body 142
    memset(pkt.m_sFromName, 0, sizeof(pkt.m_sFromName));
    memset(pkt.m_sMessage, 0, sizeof(pkt.m_sMessage));
    pkt.m_nPlayerSeq = 0;
    pkt.m_nResponse  = 0;
    pkt.m_nChatKind  = 7;                                 // system notice
    snprintf(pkt.m_sFromName, PLAYER_NAME_SIZE, "%s", "GM");
    snprintf(pkt.m_sMessage, 121, "%s",
             "\xbf\xee\xbf\xb5\xc0\xda\xbf\xa1 \xc0\xc7\xc7\xcf\xbf\xa9 "
             "\xbc\xad\xb9\xf6\xb0\xa1 \xc1\xbe\xb7\xe1\xb5\xc7\xbe\xfa\xbd\xc0\xb4\xcf\xb4\xd9.");
    SendAll(&pkt, 0);
}

// ---------------------------------------------------------------------------
// ExitAllPlayer @0809155c - the emergency save. For every occupied slot in
// g_PlayerPool: InsertPlayLog + SetLogOutData; if the slot is logged in,
// UpdatePlayerFields (log on failure) + ClearTodayList. Counts every occupied
// slot and logs the start/end banners (level 2; the original wrote these to
// Log/SYSTEM, this tree maps level 2 to Log/OPERATE).
// ---------------------------------------------------------------------------
static void ExitAllPlayer()
{
    LOGOUT_OPERATE("!!!!! Start emergency save routine !!!!!\n");
    int nSaved = 0;
    for (int i = 0; i < MAX_PLAYER_POOL; ++i)             // 0..999
    {
        CPlayer* p = &g_PlayerPool[i];
        if (p->m_nState == 0) continue;                   // slot check @ pool+0
        g_Sql.InsertPlayLog(p);
        g_Sql.SetLogOutData(p->m_nMemberSeq);
        if (p->m_nPlayerSeq > 0)
        {
            int nRet = g_Sql.UpdatePlayerFields(p);
            if (nRet < 0)
                LOGOUT_OPERATE("Update Error(player:%d, check:%d)\n", p->m_nPlayerSeq, nRet);
            p->m_cRandomShop.ClearTodayList();
        }
        ++nSaved;
    }
    LOGOUT_OPERATE("!!!!! End emergency (%d Saved) !!!!!\n", nSaved);
}

// ---- process-wide fatal/term signal handler ----
static void SignalKill(int nSigNum)
{
    static bool bExe = false;
    if (bExe) return;                 // re-entrancy guard (_ZZ10SignalKilliE4bExe)
    bExe = true;

    char sName[16];
    memset(sName, 0, sizeof(sName));
    switch (nSigNum)
    {
        case SIGINT:  snprintf(sName, 10, "%s", "SIGINT"); break;
        case SIGILL:  snprintf(sName, 10, "%s", "SIGILL");  break;
        case SIGABRT: snprintf(sName, 10, "%s", "SIGABRT"); break;
        case SIGFPE:  snprintf(sName, 10, "%s", "SIGFPE");  break;
        case SIGSEGV: snprintf(sName, 10, "%s", "SIGSEGV"); break;
        case SIGTERM: snprintf(sName, 10, "%s", "SIGTERM"); break;
        default:      snprintf(sName, 10, "%d", nSigNum);   break;
    }

    // SIGINT first broadcasts the shutdown notice, then falls through to the
    // emergency save like every other signal (XKICK_Game1 @08074b0c).
    if (nSigNum == SIGINT) ExitMessage();

    ExitAllPlayer();                  // emergency save (reconstructed above)
    g_Sql.InitMemberLogin();          // bulk-mark this server's players offline

    _AhnHS_CloseServerHandle(g_hServer);
    // The binary logs DEATH and [EXIT SERVER] at level 3 (Log/PACKET in the
    // original tree); keep them together here.
    LOGOUT_PACKET("DEATH: %s(pid:%d)\n", sName, (int)
#ifdef _WIN32
        _getpid()
#else
        getpid()
#endif
    );
    LOGOUT_PACKET("[EXIT SERVER] => Abnormal Terminate Process : %s\n", sName);

    if (nSigNum == SIGINT) exit(1);
    abort();
}

bool CInit::InitLogo()
{
    printf("\n");
    printf("********************************************\n");
    printf("**\x1b[33m XKicks Game Server SVN Revision \x1b[31m%03d\x1b[36m \x1b[0m**\n",
           GAME_SVN_REVISION);
    printf("********************************************\n");
    return true;
}

bool CInit::InitSignal()
{
#ifndef _WIN32
    struct sigaction tAct, tAct2;
    memset(&tAct, 0, sizeof(tAct));
    memset(&tAct2, 0, sizeof(tAct2));
    tAct.sa_handler  = SignalKill;
    tAct2.sa_handler = SIG_IGN;
    sigemptyset(&tAct.sa_mask);
    sigfillset(&tAct.sa_mask);

    const int killSigs[] = { SIGSEGV, SIGABRT, SIGILL, SIGTRAP, SIGSYS,
                             SIGXCPU, SIGXFSZ, SIGFPE, SIGINT, SIGTERM };
    for (int s : killSigs) sigaction(s, &tAct, NULL);

    const int ignSigs[] = { SIGUSR1, SIGUSR2, SIGCHLD, SIGQUIT, SIGPIPE, SIGHUP,
                            SIGTRAP, SIGABRT, SIGBUS, SIGALRM, SIGCONT,
                            SIGTSTP, SIGTTIN, SIGTTOU, SIGURG, SIGVTALRM,
                            SIGPROF, SIGWINCH, SIGIO, SIGPWR };
    for (int s : ignSigs) sigaction(s, &tAct2, NULL);
#else
    signal(SIGINT,  SignalKill);
    signal(SIGTERM, SignalKill);
    signal(SIGSEGV, SignalKill);
    signal(SIGABRT, SignalKill);
    signal(SIGFPE,  SignalKill);
    signal(SIGILL,  SignalKill);
#endif
    return true;
}

// InitMemory @080742ac: reset all players, then number the room + team pools so
// each slot carries its index as its room/team number (used as the table key).
bool CInit::InitMemory()
{
    m_nCount = 0;
    for (int i = 0; i < MAX_PLAYER_POOL; ++i)
        g_PlayerPool[i].InitPlayer();
    for (int i = 0; i < MAX_ROOM_POOL; ++i)
    {
        g_RoomPool[i].m_nState   = 0;         // binary resets room+1
        g_RoomPool[i].m_nRoomSeq = (short)i;  // binary sets short@room+4
    }
    for (int i = 0; i < MAX_TEAM_POOL; ++i)
    {
        g_TeamPool[i].m_nState = 0;           // binary resets team+0
        g_TeamPool[i].m_nNo    = (short)i;    // binary sets short@team+6
    }
    return true;
}

void CInit::InitLog(int nServerCode)
{
    snprintf(m_strServerName, 0x1f, "Game%d_", nServerCode);
    CLogManager::LOG_SYSTEM_NAME = m_strServerName;
}

void CInit::WriteBuildDate()
{
    LOGOUT_OPERATE("[BUILD] %s %s\n", __DATE__, __TIME__);
}

// ---- AhnLab HackShield call sites (inert when HackCode == 0; dummy-backed) ----
bool CInit::InitServerHack()
{
    if (g_Config.m_nHackCode == 0) return true;   // disabled in config -> no-op
    char sPath[64];
    snprintf(sPath, sizeof(sPath), "../Hack/%d.hsb", g_Config.m_nHackCode);
    g_hServer = _AhnHS_CreateServerObject(sPath);
    return (g_hServer != 0);
}

bool CInit::InitClientHack(CPlayer* /*pPlayer*/)
{
    // Intentionally a no-op: XKICK_Game1 has NO AhnLab HackShield at all (verified -
    // no InitClientHack/CreateClientObject/AhnHS_* anywhere in the binary). The
    // request/response hack flow + per-client handles are Certify-only.
    return true;
}
