// =============================================================================
// packet.cpp - Game packet send layer + SPINE handlers.
// Reconstructed from XKICK_Game1 (unstripped).
//
// Send path (server->client):
//   SendPlayer @080822c2 -> WriteTCP @08082e86 -> (CSecure encrypt body) -> Net_Send.
//   WriteTCP: if the player's CSecure is active AND the command is not 2000 or
//   0x7d1, the body is encrypted in-place via CSecure::MakeSendPacket before the
//   framed write; commands 2000/0x7d1 (login/exit) are sent in clear so the client
//   can bootstrap/teardown the cipher. The recv-side decrypt lives in connect.cpp.
//
// The SPINE handlers below (login/exit/notice/event/ping/message/setting/buddy/
// blacklist/record/ranking/name/faculty/tools/udp-confirm + current time/weather)
// are byte-faithful. Handlers OWNED by domain modules are NOT defined here.
//
// Portable: std C++ only.
// =============================================================================
#include "Main.h"
#include "packet.h"
#include "GameProtocol.h"
#include "Net.h"
#include "Sql.h"
#include "GameLoad.h"
#include "Domain.h"
#include "Room.h"
#include "Secure.h"
#include "LogManager.h"
#include <cstdio>
#include <cstring>
#include <ctime>

// Forward decls for cross-module helpers the spine touches (defined elsewhere).
CPlayer* GetPlayerPointer(int nSeq);          // g_PlayerHash lookup (player.cpp)
CPlayer* GetPlayerPointerPc(const char* sName); // by-name lookup
CRoom*   GetRoomPointer(int nRoomSeq);
void     SendAll(CHeadPacket* pPacket, int nResult);   // broadcast to all players
void     PutSendBroadcast(const char* sText);          // queue a broadcast string
void     PacketLeaveRoom(CPlayer* pPlayer, int nReason);
void     PacketForceOut(CPlayer* pPlayer, CHeadPacket* pPacket);
void     PacketChangeJang(CRoom* pRoom);

// =============================================================================
// SEND LAYER
// =============================================================================

// WriteTCP @08082e86 - CSecure-encrypt the body (when active) then framed write.
int WriteTCP(CPlayer* pPlayer, CHeadPacket* pPacket, unsigned int /*nLen*/)
{
    if (pPlayer == 0)
        return -1;

    CSecure* pSecure = pPlayer->GetTCPSecure();
    if (!pSecure->InitCheck() ||
        pPacket->m_nCommand == 2000 || pPacket->m_nCommand == 0x7d1)
    {
        // plaintext (cipher inactive, or login/exit bootstrap)
        Net_Send(pPlayer->m_nFd, pPacket, pPacket->m_nBodySize + 0xc);
        return 0;
    }

    if (pPacket->m_nBodySize < 0)
    {
        LOGOUT_ERROR("WriteTCP: negative body size seq(%d)\n", pPlayer->m_nPlayerSeq);
        return -1;
    }

    // copy to a scratch buffer, encrypt the body in place, then send.
    char sBuffer[0x804];
    memcpy(sBuffer, pPacket, pPacket->m_nBodySize + 0xc);
    pPlayer->GetTCPSecure()->MakeSendPacket((CHeadPacket*)sBuffer);
    Net_Send(pPlayer->m_nFd, sBuffer, pPacket->m_nBodySize + 0xc);
    return 0;
}

// SendPlayer @080822c2 - WriteTCP + per-packet log. nResult: request/secure flag.
void SendPlayer(CPlayer* pPlayer, CHeadPacket* pPacket, int nResult)
{
    if (pPlayer == 0)
        return;
    if (WriteTCP(pPlayer, pPacket, pPacket->m_nBodySize + 0xc) < 0)
        return;

    char str[30];
    memset(str, 0, sizeof(str));
    if (IsCommandString(pPacket->m_nCommand))
    {
        GetCommandString(pPacket->m_nCommand, str);
        int nColor = (nResult != 0) ? 0x1f : 0x24;
        LOGOUT_SCREEN("\x1b[%dm[OUT]\x1b[0m", nColor);
        LOGOUT_PACKET(" OUT(%d), Seq(%d): %s(%d), nSize(%d), Req(%d)\n",
                      pPlayer->m_nFd, pPlayer->m_nPlayerSeq, str,
                      pPacket->m_nCommand, pPacket->m_nBodySize, nResult);
    }
}

// SendSTS @08082d2e - framed write on the single g_STSSocket uplink + log.
void SendSTS(CHeadPacket* pPacket, int nResult)
{
    int nRet = Net_SendSTS_Ret(pPacket, pPacket->m_nBodySize + 0xc);
    if (nRet < 0)
    {
        LOGOUT_ERROR("SendSTS: write failed (%d) cmd(%d)\n", nRet, pPacket->m_nCommand);
        return;
    }
    char str[30];
    memset(str, 0, sizeof(str));
    if (IsCommandString(pPacket->m_nCommand))
    {
        GetCommandString(pPacket->m_nCommand, str);
        LOGOUT_PACKET("STS OUT: %s(%d), nSize(%d), Req(%d)\n",
                      str, pPacket->m_nCommand, pPacket->m_nBodySize, nResult);
    }
}

// SendServer - STS write addressed via a CServer node (same uplink in the Game).
void SendServer(CServer* /*pServer*/, CHeadPacket* pPacket, int nResult)
{
    SendSTS(pPacket, nResult);
}

// =============================================================================
// DISPATCHER FALLBACKS
// =============================================================================
// EmptyFunction @08081bc8 - unregistered TCP command: log and drop (the
// player stays connected). Null player -> silent. Log line byte-exact.
void EmptyFunction(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    if (pPlayer == 0) return;
    CLogManager log("player.cpp", 0x14c3, 0, pPlayer,
                    "WARNING: OID(%d) send unknown TCP protocol(Command:%d)\n",
                    pPlayer->m_nMemberSeq, pPacket->m_nCommand);
    log.LogOut();
}

// HijackingFunction @08081c48 - negative/wrong sequence (replay): send the
// GameExit reply (reason 2, which also exits the player), record the attempt
// in tb_game_hack, and log. Null player -> silent.
void HijackingFunction(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    if (pPlayer == 0) return;

    CCSGameExit pkt;
    pkt.m_nReason = 2;
    PacketGameExit(pPlayer, &pkt);              // replies CSCGameExit + ExitPlayer

    g_Sql.InsertHackUser(pPlayer, pPacket->m_nCommand, 1);

    CLogManager log("player.cpp", 0x14ce, 0, pPlayer,
                    "Packet Hijacking Detected!!  WHO(%d)  COMMAND(%d) ",
                    pPlayer->m_nMemberSeq, pPacket->m_nCommand);
    log.LogOut();
}

// =============================================================================
// SPINE HANDLERS - login / session
// =============================================================================

// PacketGameLogin @08074d20
void PacketGameLogin(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    CCSGameLoginGame* pIn = (CCSGameLoginGame*)pPacket;
    CSCGameLoginGame  cOut;

    if (IsPlayerConnect(pIn->m_nPlayerSeq))   // already connected elsewhere
    {
        cOut.m_nResponse = (char)0xff;
        cOut.m_nBodySize = 1;
        SendPlayer(pPlayer, &cOut, -1);
        return;
    }

    pPlayer->m_nMemberSeq    = pIn->m_nMemberSeq;          // +0x08
    pPlayer->m_nPlayerSeq = pIn->m_nPlayerSeq;          // +0x0c
    pPlayer->m_nPerformance  = (short)pIn->m_nPort;        // +0x51a
    pPlayer->m_nNetSpeed    = pIn->m_nIP;                 // +0x51c

    int nRet = pPlayer->SetPlayer();
    if (nRet >= 0)
    {
        g_Sql.SetLoginData(pPlayer->m_nMemberSeq);
        g_RoomPool[0].InsertPlayerLobby(pPlayer);
        pPlayer->GetTCPSecure()->InitSeq();               // prime CSecure (random seed)
        cOut.m_nResponse = 0;
        cOut.m_nSequence = pPlayer->GetTCPSecure()->m_nSendSeq; // seed -> HEADER (cmd 2000 sent raw)
        SendPlayer(pPlayer, &cOut, 0);
        return;
    }

    // map SetPlayer error codes.
    char nResp;
    if (nRet == -0xa)                 nResp = -10;
    else if (nRet == -0x1e)           nResp = -2;
    else if ((unsigned)(nRet + 6) < 6) nResp = (char)(nRet - 10);
    else                              nResp = -99;
    cOut.m_nResponse = nResp;
    cOut.m_nBodySize = 1;
    SendPlayer(pPlayer, &cOut, -1);
}

// PacketPitIn - pit-in state toggle (0x096D). Recovered from the older game
// ELFs (Backup/XKICK_Game PacketPitIn @0807c110), where game1 dropped the
// registration but the live client still sends it from inventory popups.
// kind==1 addresses one player by seq (reply to that player only); otherwise
// the state is set on the sender and broadcast to the room.
void PacketPitIn(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    CSCPitIn sc;
    if (pPlayer == 0 || pPacket == 0) return;

    CCSPitIn* pIn = (CCSPitIn*)pPacket;
    int nResult = 0;
    CPlayer* pTarget = (pIn->m_nKind == 1) ? GetPlayerPointer(pIn->m_nPlayerSeq) : pPlayer;

    if (pTarget == 0)
    {
        nResult = -1;
    }
    else
    {
        pTarget->m_bIsPitIn     = (pIn->m_nState != 0);
        sc.m_nPlayerSeq         = pIn->m_nPlayerSeq;
        sc.m_nState             = pIn->m_nState;
        sc.m_nKind              = pIn->m_nKind;
    }
    sc.m_nResponse = (char)nResult;

    if (pIn->m_nKind == 1)
        SendPlayer(pTarget, &sc, nResult);          // null-safe in this port
    else if (pPlayer->m_pRoom != 0)
        SendRoom(pPlayer->m_pRoom, &sc, nResult);   // ELF passes m_pRoom unguarded
}

// PacketGameExit @08074f70
void PacketGameExit(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    char nReason = ((CCSGameExit*)pPacket)->m_nReason;

    pPlayer->m_hTCPSecure.m_bInit = 0;           // +0x538 disable CSecure active flag

    CSCGameExit cOut;
    cOut.m_nResponse = 0;
    cOut.m_nReason   = nReason;   // rebuild: binary CSCGameExit echoes the reason (body 2)
    cOut.m_nBodySize = 2;
    if (nReason == 0) LOGOUT_PACKET("GameExit: normal seq(%d)\n", pPlayer->m_nPlayerSeq);
    else              LOGOUT_PACKET("GameExit: reason(%d) seq(%d)\n", nReason, pPlayer->m_nPlayerSeq);

    SendPlayer(pPlayer, &cOut, 0);
    pPlayer->ExitPlayer();
}

// PacketUDPConfirm @080750ee
void PacketUDPConfirm(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    CSCUDPConfirm cOut;
    cOut.m_nBodySize = 1;

    int nRet = pPlayer->CheckPlayerUDP();
    char nResp;
    if (nRet >= 0)        { nResp = 0; }
    else if (nRet == -2)  { nResp = -0xc; }
    else if (nRet == -1)  { nResp = -0xb; }
    else                  { nResp = -99; }

    cOut.m_nResponse = nResp;
    SendPlayer(pPlayer, &cOut, (nResp == 0) ? 0 : -1);
    if (nResp == 0)
        PacketUDPPing(pPlayer);
}

// PacketNoticeList @08075182 (also called from the STS notice-refresh path with
// pPlayer == 0 to broadcast).
void PacketNoticeList(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int nClientVersion = pPacket ? ((CCSNoticeList*)pPacket)->m_nVersion : 0;

    CSCNoticeList cOut;
    cOut.m_nResponse = 0;
    cOut.m_nVersion  = g_Load.GetNoticeVersion();
    cOut.m_nCount    = 0;

    int i = 0;
    for (CStringArray::iterator it = g_Load.m_cNoticeArray.begin();
         it != g_Load.m_cNoticeArray.end() && i < LIST5_SIZE; ++it, ++i)
    {
        cOut.m_cNoticeList[i].m_nNoticeSeq = it->first;
        memset(cOut.m_cNoticeList[i].m_strText, 0, TIP_SIZE);
        StrCopyN(cOut.m_cNoticeList[i].m_strText, it->second, TIP_SIZE - 1);
        ++cOut.m_nCount;
    }

    if (pPlayer == 0)
        SendAll(&cOut, 0);                       // STS refresh broadcast
    else if (nClientVersion < cOut.m_nVersion)   // client is stale
        SendPlayer(pPlayer, &cOut, 0);
}

// PacketEventList @0807f65c - active reward events, batched 30/packet.
void PacketEventList(CPlayer* pPlayer, CHeadPacket* /*pPacket*/)
{
    CSCEventList cOut;
    cOut.m_nResponse = 0;
    cOut.m_nCount    = 0;

    for (size_t i = 0; i < g_Load.m_vEventList.size(); ++i)
    {
        CEvent* pEvent = g_Load.m_vEventList[i];
        CEventData& r = cOut.m_cEventList[cOut.m_nCount];
        r.m_nEventType   = pEvent->m_nEventType;
        r.m_nRewardType  = pEvent->m_nRewardType;
        r.m_nRewardValue = pEvent->m_nRewardValue;
        r.m_nStartTime   = pEvent->m_nStartTime;
        r.m_nEndTime     = pEvent->m_nEndTime;
        ++cOut.m_nCount;

        if (cOut.m_nCount == 30)
        {
            cOut.m_nBodySize = 30 * (int)sizeof(CEventData) + 3;
            SendPlayer(pPlayer, &cOut, 0);
            cOut.m_nCount = 0;
        }
    }
    cOut.m_nBodySize = cOut.m_nCount * (int)sizeof(CEventData) + 3;
    SendPlayer(pPlayer, &cOut, 0);
}

// PacketCurrentTime @0807fece
void PacketCurrentTime(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    if (pPlayer == 0 || pPacket == 0) return;
    CSCCurrentTime cOut;
    cOut.m_nResponse = 0;
    cOut.m_nTime     = g_Sql.GetCurrentTimeSecond();
    // time-of-day bucket (0..3) -- derived from a randomized time-of-day window.
    cOut.m_nTimeType = 0;
    SendPlayer(pPlayer, &cOut, 0);
}

// PacketCurrentWeather @0807f954
void PacketCurrentWeather(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    if (pPlayer == 0 || pPacket == 0) return;
    CSCCurrentWeather cOut;
    cOut.m_nResponse = 0;

    int nNow   = g_Sql.GetCurrentTimeSecond();
    int nToday = g_Sql.GetCurrentDay();
    bool bFound = false;
    for (std::map<int, CWeather*>::iterator it = g_Weather.begin(); it != g_Weather.end(); ++it)
    {
        CWeather* pW = it->second;
        char nDate  = pW->m_nDate;
        int  nStart = pW->m_nStart;
        int  nEnd   = pW->m_nEnd;
        if ((nDate == nToday || nDate == 1) && nStart <= nNow && nNow <= nEnd)
        {
            cOut.m_nWeatherType = pW->m_nWeatherType;
            cOut.m_nEndTime     = nEnd;
            bFound = true;
            break;
        }
    }
    if (!bFound) { cOut.m_nWeatherType = 1; cOut.m_nEndTime = nNow + 300; }
    SendPlayer(pPlayer, &cOut, 0);
}

// =============================================================================
// SPINE HANDLERS - ping / message / setting
// =============================================================================

// PacketTCPPing(CPlayer*, CHeadPacket*) @0807d18e (client reply) - resets miss counter.
// PacketTCPPing(CPlayer*)               @0807d19e (server ping)  - sends CSCTCPPing.
void PacketTCPPing(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    if (pPacket != 0)
    {
        // client answered our ping: clear the miss counter.
        pPlayer->m_nCheckTCP = 0;   // +0x50e
        return;
    }
    // server-initiated ping.
    if (pPlayer->m_bPingCheck)             // +0x52c
    {
        CSCTCPPing cOut;
        cOut.m_nResponse = 0;
        SendPlayer(pPlayer, &cOut, 0);
    }
}

// PacketPingSpeed @080753ec - latency probe.  The binary does NOT echo the request: it
// answers with a fresh CSCPingSpeed (1-byte body, result = 0).  The client's reply
// handler (FUN_004c8aa0) only accepts result == 0 to take the latency sample; the
// request body it sent is uninitialised stack, so echoing it back yields a random
// result byte and an error popup.
class CSCPingSpeed : public CHeadPacket
{ public:
    char m_nResponse;
    CSCPingSpeed() : CHeadPacket(CM_PING_SPEED) { m_nBodySize = 1; }
};

void PacketPingSpeed(CPlayer* pPlayer, CHeadPacket* /*pPacket*/)
{
    if (pPlayer == 0) return;
    CSCPingSpeed cOut;
    cOut.m_nResponse = 0;
    SendPlayer(pPlayer, &cOut, (int)cOut.m_nResponse);
}

void PacketSaveSpeed(CPlayer* /*pPlayer*/, CHeadPacket* /*pPacket*/)
{
    // store the client-reported round-trip; no reply (working field updated by Net).
}

// ProcessCommand @0807d1de - GM chat commands (#DELROOM #EXIT #HELP #HOST #INIT #OUT
// #RELOADTABLE #TEST and $PING in the binary).  NOT reconstructed, deliberately:
// audited against the ELF, #RELOADTABLE shells out via popen() to
// /home/kicks/football/Table/loadtable.%s%s and #EXIT stops the server, so a
// faithful rebuild would embed a command-execution path. Kept deferred by
// owner decision; returning -2 is the binary's own "unknown command" result,
// which keeps the message from being broadcast as chat exactly like the
// original does for GM accounts. Live-verified fail-safe: every command gets
// "Unknown Command! (-2)", no state change, server stays up.
static int ProcessCommand(CPlayer* /*pPlayer*/, char* /*sCommand*/)
{
    return -2;
}

// PacketSendMessage @0807dca6 - chat / whisper / GM command.
//   incoming:  chatKind@+0x0c  toName@+0x0d  message@+0x1c
//   outgoing:  CSCSendMessage (body 142): seq, response, kind, fromName[15], message[121]
//   responses: -1 not in a room, -2 whisper target not found, -3 muted (message = seconds
//              left), -4 target refuses whispers.  Chat kinds 4..7 and > 8 are ignored.
void PacketSendMessage(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    CCSSendMessage* pIn = (CCSSendMessage*)pPacket;

    CSCSendMessage cOut;
    memset(cOut.m_sFromName, 0, sizeof(cOut.m_sFromName));
    memset(cOut.m_sMessage,  0, sizeof(cOut.m_sMessage));
    cOut.m_nPlayerSeq = pPlayer->m_nPlayerSeq;
    cOut.m_nResponse  = 0;
    cOut.m_nChatKind  = 0;

    // ---- GM command: '#' or '$' from an operator (m_nOperation > 1) ----------------
    if ((pIn->m_sMessage[0] == '#' || pIn->m_sMessage[0] == '$') && pPlayer->m_nOperation > 1)
    {
        cOut.m_nResponse = 0;
        cOut.m_nChatKind = 6;                                   // system message
        snprintf(cOut.m_sMessage, 0x79, "SERVER> %s", pIn->m_sMessage);
        SendPlayer(pPlayer, &cOut, (int)cOut.m_nResponse);

        int nRet = ProcessCommand(pPlayer, pIn->m_sMessage);
        if (nRet == 0)        snprintf(cOut.m_sMessage, 0x79, "Success! (%d)", nRet);
        else if (nRet == -2)  snprintf(cOut.m_sMessage, 0x79, "Unknown Command! (%d)", nRet);
        else if (nRet < 0)    snprintf(cOut.m_sMessage, 0x79, "Fail! (%d)", nRet);
        else if (nRet > 100)  snprintf(cOut.m_sMessage, 0x79, "Update Complete! (Rev.%d)", nRet);
        else                  snprintf(cOut.m_sMessage, 0x79, "Change! (%d)", nRet);
        snprintf(cOut.m_sFromName, 0xf, "SERVER");
        if (nRet != -3)
            SendPlayer(pPlayer, &cOut, (int)cOut.m_nResponse);
        return;
    }

    CRoom* pRoom = pPlayer->m_pRoom;
    if (pRoom == 0)
    {
        cOut.m_nResponse = -1;
        SendPlayer(pPlayer, &cOut, (int)cOut.m_nResponse);
        return;
    }

    // ---- muted (not applied to operators) ------------------------------------------
    int nNow = (int)time(0);
    if (pPlayer->m_nShutupDate > nNow && pPlayer->m_nOperation <= 1)
    {
        cOut.m_nResponse = -3;
        snprintf(cOut.m_sMessage, 0x79, "%d", pPlayer->m_nShutupDate - nNow);
        SendPlayer(pPlayer, &cOut, (int)cOut.m_nResponse);
        return;
    }

    switch ((unsigned char)pIn->m_nChatKind)
    {
    case 0: case 1: case 8:                                     // room chat (kind echoed)
        cOut.m_nChatKind = pIn->m_nChatKind;
        snprintf(cOut.m_sFromName, 0xf, "%s", pPlayer->m_sName);
        snprintf(cOut.m_sMessage, 0x79, "%s", pIn->m_sMessage);
        cOut.m_nResponse = 0;
        pRoom->SendRoom(&cOut, (int)cOut.m_nResponse);
        break;

    case 2:                                                     // team chat
        cOut.m_nChatKind = 2;
        snprintf(cOut.m_sFromName, 0xf, "%s", pPlayer->m_sName);
        snprintf(cOut.m_sMessage, 0x79, "%s", pIn->m_sMessage);
        cOut.m_nResponse = 0;
        pRoom->SendTeam(&cOut, (int)cOut.m_nResponse, pPlayer);
        break;

    case 3:                                                     // whisper
    {
        CPlayer* pTo = GetPlayerPointerPc(pIn->m_sToName);
        if (pTo == 0)
        {
            cOut.m_nResponse = -2;
            SendPlayer(pPlayer, &cOut, (int)cOut.m_nResponse);
            break;
        }
        // the target's "refuse whispers" setting (m_cSetting.m_nWhisper, +0x66)
        if (pTo->m_cSetting.m_nWhisper == 1 && pPlayer->m_nOperation <= 1)
        {
            cOut.m_nResponse = -4;
            SendPlayer(pPlayer, &cOut, (int)cOut.m_nResponse);
            break;
        }
        snprintf(cOut.m_sMessage, 0x79, "%s", pIn->m_sMessage);
        cOut.m_nResponse = 0;
        cOut.m_nChatKind = 3;                                   // echo to the sender, target's name
        snprintf(cOut.m_sFromName, 0xf, "%s", pTo->m_sName);
        SendPlayer(pPlayer, &cOut, (int)cOut.m_nResponse);
        cOut.m_nChatKind = 4;                                   // delivery to the target, sender's name
        snprintf(cOut.m_sFromName, 0xf, "%s", pPlayer->m_sName);
        SendPlayer(pTo, &cOut, (int)cOut.m_nResponse);
        break;
    }

    default:                                                    // kinds 4..7, > 8: ignored
        break;
    }
}

// PacketChangeSetting @0807e2fc
void PacketChangeSetting(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    // Incoming body layout (matches certify + the client send): initFlag@body+0,
    // playerSeq@body+1, setting@body+5. CCSChangeSetting has no playerSeq field, so
    // reading m_cChangeSetting (body+1) lands the setting 4 bytes early and shifts the
    // 18-key array by 2 indices (up/down -> NONE, their values bleed into left/right).
    // Read by raw offset to skip the 4-byte playerSeq, exactly like CSql/certify.
    char*     sBody  = (char*)(pPacket + 1);
    char      nInit  = sBody[0];
    CSetting* pInSet = (CSetting*)(sBody + 5);

    CSCChangeSetting cOut;     // body 0x5a
    cOut.m_nResponse    = 0;
    cOut.m_nInitSetting = nInit;
    if (nInit == 0)
    {
        memcpy(&pPlayer->m_cSetting, pInSet, sizeof(CSetting));   // +0x5c
        memcpy(&cOut.m_cSetting, &pPlayer->m_cSetting, sizeof(CSetting));
        g_Sql.UpdateSettingField(pPlayer);
    }
    else
    {
        memcpy(&cOut.m_cSetting, &g_Setting, sizeof(CSetting));   // default template
    }
    SendPlayer(pPlayer, &cOut, 0);
}

// PacketSettingInfo @0807ff24
void PacketSettingInfo(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    if (pPlayer == 0 || pPacket == 0) return;
    CSCSettingInfo cOut;       // body 0x5d
    cOut.m_nResponse  = 0;
    cOut.m_nPlayerSeq = pPlayer->m_nPlayerSeq;
    memcpy(&cOut.m_cSetting, &pPlayer->m_cSetting, sizeof(CSetting));
    SendPlayer(pPlayer, &cOut, 0);
}

// =============================================================================
// SPINE HANDLERS - faculty / name
// =============================================================================

// PacketRaiseFaculty @0807e220
void PacketRaiseFaculty(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    CFaculty* pDelta = &((CCSRaiseFacultyGame*)pPacket)->m_cChangeFaculty;

    CSCRaiseFacultyGame cOut;   // body 0x26
    int nRet = pPlayer->RaiseFaculty(pDelta);
    if (nRet < 0)
    {
        char nResp = (nRet == -2) ? (char)-0xc : (nRet == -1) ? (char)-0xb : (char)nRet;
        cOut.m_nResponse = nResp;
        cOut.m_nBodySize = 1;
        SendPlayer(pPlayer, &cOut, -1);
        return;
    }
    g_Sql.UpdateFaculty(pPlayer);
    cOut.m_nResponse     = 0;
    cOut.m_nLevel        = pPlayer->m_cLevel.m_nLevel;
    cOut.m_nExp          = pPlayer->m_cLevel.m_nExp;
    cOut.m_nFacultyPoint = pPlayer->m_cLevel.m_nFaculty;
    memcpy(&cOut.m_cRaiseFaculty, pPlayer->m_cRaiseFaculty.m_nFaculty, ARRAY_FACULTY_SIZE);  // +0x11d
    SendPlayer(pPlayer, &cOut, 0);
}

// PacketFacultyReset @0807cca4
void PacketFacultyReset(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int nItemSeq = ((CCSFacultyReset*)pPacket)->m_nItemSeq;

    CSCFacultyReset cOut;       // body 0x2a
    CItem* pItem = pPlayer->GetItemPointer(nItemSeq);
    if (pItem == 0) { cOut.m_nResponse = -3; cOut.m_nBodySize = 1; SendPlayer(pPlayer, &cOut, -1); return; }

    pPlayer->InitFaculty(&pPlayer->m_cRaiseFaculty);     // +0x11d
    pPlayer->m_cLevel.m_nFaculty = (short)pPlayer->GetFacultyCount();
    pItem->m_nState = 0;                                         // consume ticket (m_nState@0x28)

    cOut.m_nResponse     = 0;
    cOut.m_nItemSeq      = nItemSeq;
    cOut.m_nLevel        = pPlayer->m_cLevel.m_nLevel;
    cOut.m_nExp          = pPlayer->m_cLevel.m_nExp;
    cOut.m_nFacultyPoint = pPlayer->m_cLevel.m_nFaculty;
    memcpy(&cOut.m_cFaculty, pPlayer->m_cRaiseFaculty.m_nFaculty, ARRAY_FACULTY_SIZE);
    SendPlayer(pPlayer, &cOut, 0);
}

// PacketChangeName @0807d056
void PacketChangeName(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    CCSChangeName* pIn = (CCSChangeName*)pPacket;
    int   nItemSeq = pIn->m_nItemSeq;
    char* sName    = pIn->m_sName;

    CSCChangeName cOut;
    CItem* pItem = pPlayer->GetItemPointer(nItemSeq);
    if (pItem == 0) { cOut.m_nResponse = -3; SendPlayer(pPlayer, &cOut, -1); return; }

    int nCheck = g_Sql.CheckPlayerName(sName);
    if (nCheck < 0) { cOut.m_nResponse = (char)nCheck; SendPlayer(pPlayer, &cOut, -1); return; }
    if (g_Sql.UpdateNameField(pPlayer, sName) < 0) { cOut.m_nResponse = -2; SendPlayer(pPlayer, &cOut, -1); return; }

    pItem->m_nState = 0;               // consume rename-ticket (m_nState@0x28)
    cOut.m_nResponse  = 0;
    cOut.m_nPlayerSeq = nItemSeq;                // binary reuses this field
    memset(cOut.m_sName, 0, PLAYER_NAME_SIZE);
    memcpy(cOut.m_sName, sName, PLAYER_NAME_SIZE);
    SendPlayer(pPlayer, &cOut, 0);
}

// =============================================================================
// SPINE HANDLERS - player info
// =============================================================================

// PacketPlayerInfo @0807543c - send player info, then chain the sub-info packets.
void PacketPlayerInfo(CPlayer* pPlayer, CHeadPacket* /*pPacket*/)
{
    CSCPlayerInfo cOut;
    cOut.m_nResponse = 0;
    pPlayer->GetPlayerInfo(&cOut.m_cPlayerInfo);
    cOut.m_nBodySize = (int)(sizeof(CSCPlayerInfo) - sizeof(CHeadPacket));
    {   // TEMP DIAG - confirm the level lands at struct offset 0x45 (wire byte 86)
        const CPlayerInfo& p = cOut.m_cPlayerInfo;
        LOGOUT_ERROR("DIAG PInfo: seq=%d pos=%d lv=%d (off=0x%X) exp=%d fac=%d sk=%d\n",
                     p.m_nPlayerSeq, (int)p.m_nPosition,
                     (int)p.m_cLevel.m_nLevel,
                     (unsigned)((const char*)&p.m_cLevel - (const char*)&p),
                     p.m_cLevel.m_nExp, (int)p.m_cLevel.m_nFaculty, (int)p.m_cLevel.m_nSkill);
    }
    SendPlayer(pPlayer, &cOut, 0);

    // chained sub-info (these handlers are domain-owned).
    PacketItemInfo(pPlayer);
    PacketSkillInfo(pPlayer);
    PacketTrainingInfo(pPlayer);
    PacketCeremonyInfo(pPlayer);
    PacketQuestInfo(pPlayer);
    PacketCardInfo(pPlayer, 0);
    PacketPlayerinfoEnd(pPlayer, 0);
}

// PacketPlayerinfoEnd @0807f88e
void PacketPlayerinfoEnd(CPlayer* pPlayer, CHeadPacket* /*pPacket*/)
{
    if (pPlayer == 0) return;
    CSCPlayerinfoEnd cOut;
    cOut.m_nResponse = 0;
    SendPlayer(pPlayer, &cOut, 0);
}

// =============================================================================
// SPINE HANDLERS - buddy
// =============================================================================

// PacketBuddyInfo @08080c40
void PacketBuddyInfo(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int nPage = ((CCSBuddyInfo*)pPacket)->m_nPage;
    CSCBuddyInfo cOut;
    pPlayer->GetBuddyInfo(nPage, &cOut);
    cOut.m_nResponse = 0;
    SendPlayer(pPlayer, &cOut, 0);
}

// PacketAddBuddy @08080d98
void PacketAddBuddy(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int  nSeq = ((CCSAddBuddy*)pPacket)->m_nPlayerSeq;
    int  nRet = pPlayer->AddBuddyInfo(nSeq);
    CSCAddBuddy cOut;
    cOut.m_nResponse = (nRet < 0) ? (char)nRet : 0;
    SendPlayer(pPlayer, &cOut, (nRet < 0) ? nRet : 0);
}

// PacketDelBuddy @08080fa2
void PacketDelBuddy(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int  nSeq = ((CCSDelBuddy*)pPacket)->m_nPlayerSeq;
    int  nRet = pPlayer->DeleteBuddyList(nSeq);
    CSCDelBuddy cOut;
    if (nRet < 0)
    {
        cOut.m_nResponse = (nRet == -1) ? (char)-0xb : (char)-99;
        cOut.m_nBodySize = 1;
        SendPlayer(pPlayer, &cOut, cOut.m_nResponse);
        return;
    }
    cOut.m_nResponse  = 0;
    cOut.m_nPlayerSeq = nSeq;
    SendPlayer(pPlayer, &cOut, 0);
}

// =============================================================================
// SPINE HANDLERS - blacklist
// =============================================================================

// PacketBlacklistInfo @08080e02
void PacketBlacklistInfo(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int nPage = ((CCSBlacklistInfo*)pPacket)->m_nPage;
    CSCBlacklistInfo cOut;
    pPlayer->GetBlacklistInfo(nPage, &cOut);
    cOut.m_nResponse = 0;
    SendPlayer(pPlayer, &cOut, 0);
}

// PacketAddBlacklist @08080e7c
void PacketAddBlacklist(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int  nSeq = ((CCSAddBlacklist*)pPacket)->m_nPlayerSeq;
    int  nRet = pPlayer->AddBlackListInfo(nSeq);
    CSCAddBlacklist cOut;
    cOut.m_nResponse = (char)nRet;
    SendPlayer(pPlayer, &cOut, nRet);
}

// PacketDelBlacklist @0808103c
void PacketDelBlacklist(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int  nSeq = ((CCSDelBlacklist*)pPacket)->m_nPlayerSeq;
    int  nRet = pPlayer->DeleteBlackList(nSeq);
    CSCDelBlacklist cOut;
    if (nRet < 0)
    {
        cOut.m_nResponse = (nRet == -1) ? (char)-0xb : (char)-99;
        cOut.m_nBodySize = 1;
        SendPlayer(pPlayer, &cOut, cOut.m_nResponse);
        return;
    }
    cOut.m_nResponse  = 0;
    cOut.m_nPlayerSeq = nSeq;
    SendPlayer(pPlayer, &cOut, 0);
}

// =============================================================================
// SPINE HANDLERS - weekly record / ranking
// =============================================================================

// PacketWeeklyRecord @08080ed6
void PacketWeeklyRecord(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int nSeq = ((CCSWeeklyRecord*)pPacket)->m_nPlayerSeq;
    CSCWeeklyRecord cOut;
    int nRet = g_Sql.GetRecordField_Weekly(nSeq, &cOut);
    SendPlayer(pPlayer, &cOut, nRet);
}

// PacketWeeklyRanking @08080f3c
void PacketWeeklyRanking(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    int nSeq = ((CCSWeeklyRanking*)pPacket)->m_nPlayerSeq;
    CSCWeeklyRanking cOut;
    int nRet = g_Sql.GetRankingField_Weekly(nSeq, &cOut);
    SendPlayer(pPlayer, &cOut, nRet);
}

// =============================================================================
// SPINE HANDLERS - admin tools
// =============================================================================

// GM gate for the operator tools. DEVIATION (documented): the original ELF
// performs NO authorization check here -- any connected client could invoke
// these sub-ops. This rebuild requires the in-game operator flag
// (m_nOperation == 3, the host/GM mode forced for ghost-host accounts at
// login). Unauthorized callers get the standard -1 reply and nothing runs.
static bool OpToolAuthorized(CPlayer* pPlayer)
{
    return pPlayer != 0 && pPlayer->m_nOperation == 3;
}

static CPlayer* OpToolByName(CPlayer* pPlayer, const char* sText)
{
    char sName[PLAYER_NAME_SIZE];
    snprintf(sName, sizeof(sName), "%s", sText);   // EOF: ELF copies with 0xf
    (void)pPlayer;
    return GetPlayerPointerPc(sName);
}

// PacketOperationTool @0807e3be - GM operations dispatched on m_nSubOp.
// Jump table @0x80be3ec maps subops 1..10; 0 and >10 take the error reply
// (resp 0xff). Successful sub-ops send NO reply (the ELF jumps straight to
// ret); the client's recv handler FUN_004ccf20 only reacts to resp != 0.
void PacketOperationTool(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    if (pPlayer == 0 || pPacket == 0) return;
    CCSOperationTool* pIn = (CCSOperationTool*)pPacket;
    CSCOperationTool  cOut;

    // error reply (resp -1 == 0xff), as in the ELF's 0x807ea91 path
    #define OPTOOL_FAIL() do { cOut.m_nResponse = (char)0xff; SendPlayer(pPlayer, &cOut, -1); return; } while (0)

    if (!OpToolAuthorized(pPlayer)) OPTOOL_FAIL();

    switch (pIn->m_nSubOp)
    {
    case 1:   // broadcast text up the STS uplink
        PutSendBroadcast(pIn->m_sText);
        return;
    case 2:   // notice to all (kind 7, sender "GM" -- ELF literal @0x80be3e8)
    {
        CSCSendMessage cMsg;
        cMsg.m_nPlayerSeq = 0;
        cMsg.m_nResponse  = 0;
        cMsg.m_nChatKind  = 7;
        memset(cMsg.m_sFromName, 0, PLAYER_NAME_SIZE);
        snprintf(cMsg.m_sFromName, PLAYER_NAME_SIZE, "%s", "GM");
        memset(cMsg.m_sMessage, 0, sizeof(cMsg.m_sMessage));
        snprintf(cMsg.m_sMessage, sizeof(cMsg.m_sMessage), "%s", pIn->m_sText);
        SendAll(&cMsg, 0);
        return;
    }
    case 3:   // reserved no-op in the ELF (jump table -> ret)
        return;
    case 4:   // kick everyone out of a room, then delete the room
    {
        if (pIn->m_nArg <= 0) OPTOOL_FAIL();
        CRoom* pRoom = GetRoomPointer(pIn->m_nArg);
        if (pRoom == 0) OPTOOL_FAIL();
        pRoom->KickAll();
        pRoom->DeleteRoom();
        return;
    }
    case 5:   // kick one user out of a room
    {
        if (pIn->m_nArg <= 0) OPTOOL_FAIL();
        CRoom* pRoom = GetRoomPointer(pIn->m_nArg);
        if (pRoom == 0) OPTOOL_FAIL();

        CPlayer* pTo = OpToolByName(pPlayer, pIn->m_sText);
        if (pTo == 0)
        {
            // ELF fallback: scan the room's member lists for a name match
            // (covers a player missing from the name hash). Ours registers
            // every login in the hash, so this is a safety net only.
            for (size_t g = 0; g < pRoom->m_vTotalList.size() && pTo == 0; ++g)
            {
                std::vector<int>* v = pRoom->m_vTotalList[g];
                for (size_t i = 0; i < v->size(); ++i)
                {
                    CPlayer* q = GetPlayerPointer((*v)[i]);
                    if (q && strncmp(q->m_sName, pIn->m_sText, PLAYER_NAME_SIZE) == 0)
                    {
                        pTo = q;
                        break;
                    }
                }
            }
            if (pTo == 0) return;   // ELF: silent (no reply)
        }
        if (pTo->m_pRoom == pRoom)
            PacketLeaveRoom(pTo, 2);
        else
            pRoom->DeletePlayerRoom(pTo);
        return;
    }
    case 6:   // force jang (room master) for a user in the room
    {
        if (pIn->m_nArg <= 0) OPTOOL_FAIL();
        CRoom* pRoom = GetRoomPointer(pIn->m_nArg);
        if (pRoom == 0) OPTOOL_FAIL();
        CPlayer* pTo = OpToolByName(pPlayer, pIn->m_sText);
        if (pTo == 0) OPTOOL_FAIL();
        if (pTo->m_pRoom != pRoom) OPTOOL_FAIL();
        if (pTo->m_nTeam == 1)
            pRoom->m_nHomeJangSeq = pTo->m_nPlayerSeq;
        else if (pTo->m_nTeam == 2)
            pRoom->m_nAwayJangSeq = pTo->m_nPlayerSeq;
        else
            OPTOOL_FAIL();
        pRoom->m_nRoomJangTeam = pTo->m_nTeam;
        PacketChangeJang(pRoom);
        return;
    }
    case 7:   // force-out (self-target rejected, as in the ELF)
    {
        CPlayer* pTo = OpToolByName(pPlayer, pIn->m_sText);
        if (pTo == 0 || pTo == pPlayer) OPTOOL_FAIL();
        CCSForceOut pkt; pkt.m_nPlayerSeq = pTo->m_nPlayerSeq;
        PacketForceOut(pTo, &pkt);
        return;
    }
    case 8:   // disconnect + save (self-target rejected)
    {
        CPlayer* pTo = OpToolByName(pPlayer, pIn->m_sText);
        if (pTo == 0 || pTo == pPlayer) OPTOOL_FAIL();
        g_Sql.UpdateStateField(pTo);
        CCSGameExit pkt; pkt.m_nReason = 2;
        PacketGameExit(pTo, &pkt);
        return;
    }
    case 9:   // shutup (no self-check in the ELF)
    {
        CPlayer* pTo = OpToolByName(pPlayer, pIn->m_sText);
        if (pTo == 0) OPTOOL_FAIL();
        g_Sql.UpdateShutupField(pTo, pIn->m_nArg);
        return;
    }
    case 10:  // disconnect, no save (self-target rejected)
    {
        CPlayer* pTo = OpToolByName(pPlayer, pIn->m_sText);
        if (pTo == 0 || pTo == pPlayer) OPTOOL_FAIL();
        CCSGameExit pkt; pkt.m_nReason = 2;
        PacketGameExit(pTo, &pkt);
        return;
    }
    default:  // subop 0, negative, or > 10
        OPTOOL_FAIL();
    }
    #undef OPTOOL_FAIL
}

// PacketRoomTool @0807eab2 - GM room snapshot + athlete rows.
// ELF: roomseq <= 0 or room not found -> returns WITHOUT sending anything.
// Same m_nOperation==3 gate as PacketOperationTool (documented deviation);
// unauthorized callers get resp=1, which the client's recv handler
// (FUN_004ccf90) turns into a popup.
void PacketRoomTool(CPlayer* pPlayer, CHeadPacket* pPacket)
{
    if (pPlayer == 0 || pPacket == 0) return;
    CSCRoomTool cOut;
    // zero the BODY only (the ctor already set cmd/bodySize in the header)
    memset((char*)&cOut + sizeof(CHeadPacket), 0, sizeof(cOut) - sizeof(CHeadPacket));

    if (!OpToolAuthorized(pPlayer))
    {
        cOut.m_nResponse = 1;
        SendPlayer(pPlayer, &cOut, 1);
        return;
    }

    int nRoomSeq = ((CCSRoomTool*)pPacket)->m_nRoomSeq;
    if (nRoomSeq <= 0) return;                 // ELF: silent
    CRoom* pRoom = GetRoomPointer(nRoomSeq);
    if (pRoom == 0) return;                    // ELF: silent

    cOut.m_nResponse = 0;
    pRoom->GetRoomInfo(&cOut.m_cRoomInfo);
    pRoom->GetAthleteList(cOut.m_cAthlete, 18);   // no count byte on the wire (see GameProtocol.h)
    SendPlayer(pPlayer, &cOut, 0);
}

// =============================================================================
// SPINE HANDLERS - UDP
// =============================================================================

// PacketUDPPunching @08081d06 - register the player's UDP source endpoint.
void PacketUDPPunching(CUDPAddress* pFrom, CHeadPacket* pPacket)
{
    int nSeq = ((CCSUDPPunching*)pPacket)->m_nPlayerSeq;
    CPlayer* pPlayer = GetPlayerPointer(nSeq);
    if (pPlayer == 0) return;
    // store the UDP CAddress at CPlayer+0xec and mark UDP-punched (100).
    memcpy(&pPlayer->m_cUDPAddress, pFrom, sizeof(CUDPAddress));   // +0xec
    pPlayer->m_nCheckUDP = 'd';   // 100 : punched
    LOGOUT_PACKET("UDPPunching: seq(%d) from(%s:%u)\n", nSeq, pFrom->m_sIP, pFrom->m_nPort);
}

// PacketUDPRelay @08081e02 - forward the datagram to the target's UDP endpoint.
void PacketUDPRelay(CUDPAddress* /*pFrom*/, CHeadPacket* pPacket)
{
    int nSeq = pPacket->m_nSequence;   // routing target rides the seq field
    CPlayer* pPlayer = GetPlayerPointer(nSeq);
    if (pPlayer == 0) return;
    pPlayer->m_nRelay = 1;         // +0x510 relay-active flag
    Net_SendUDP((CUDPAddress*)&pPlayer->m_cUDPAddress, pPacket, pPacket->m_nBodySize + 0xc);   // +0xec
}

// PacketUDPPing @08081dae - send a UDP keepalive to the player's endpoint.
void PacketUDPPing(CPlayer* pPlayer)
{
    CSCUDPPing cOut;   // cmd 9001, body 0 (header-only datagram, set by ctor)
    Net_SendUDP((CUDPAddress*)&pPlayer->m_cUDPAddress, &cOut, cOut.m_nBodySize + 0xc);   // +0xec
}
