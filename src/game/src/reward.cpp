// =============================================================================
// reward.cpp - match-result reward chain + object granters.
// Reconstructed byte-faithfully from XKICK_Game1 (unstripped ELF) by reading the
// i386 disassembly (objdump) of:
//
//   CPlayer::SetLevel            @08089d02   match result -> exp / point / level
//   CPlayer::GetConsumeItem      @0808981a   equipped boost items -> exp% / point%
//   CPlayer::GetMissionPoint     @0808aab0   room mission evaluator (23 kinds)
//   CPlayer::GetPointRoomResult  @0808af98   stake-room win/lose point swing
//   CPlayer::IsTransJob          @08090c18   job-change gate (levels 10 / 20)
//   CPlayer::RewardCard          @080900f4   card grant (codes 701 / 702)
//   GetCardPositionTrans         @08097a10   fixed-position card roll
//   CPlayer::RewardItem          @0808d792   quest item grant
//   CPlayer::RewardSkill         @0808e8a8   quest skill grant
//   CPlayer::RewardTraining      @0808f1ae   quest training grant
//   CPlayer::RewardCeremony      @0808fcc2   quest ceremony grant
//
// Floating point.  The binary computes in x87 extended precision, stores every float local with
// fstps (rounding to single precision) and converts to int by truncation toward zero (fistp, RC=0xC).
// The long double intermediates below follow that.  Measured against the original instruction
// sequences (reverse-engineering/precision-investigation.md): plain double is indistinguishable from
// long double; only SINGLE-precision intermediates differ.  What an optimising compiler can break is the
// float locals fA / fB: on x87 targets C++17 allows float sums to stay at 80-bit precision
// ([expr]/13 in C++17, [expr.pre]/6 in C++20) and clang -O1 and above does so, so every inexact
// float add is rounded explicitly with RoundFloat(), reproducing the binary's fstps.
//
// Intentional differences from the binary (none change observable behaviour on a
// healthy server):
//   * RewardItem's two early error paths ("bag full" / "unknown item") write the
//     error code through an UNINITIALISED pointer in the binary.  Here a carrier
//     CItem is allocated so the client still receives the same -3 / -4 reply.
//   * Error paths free the object the binary leaks.
//   * The binary's CLogManager(5) debug lines are omitted.
//   * GetBagItemByCode() in RewardItem has an unused result in the binary (the
//     item is always inserted as a new row); the call is not reproduced.
// =============================================================================
#include "Main.h"
#include "Sql.h"
#include "GameLoad.h"
#include "Domain.h"
#include "Player.h"
#include "Room.h"
#include "Global.h"
#include "LogManager.h"
#include <cstring>
#include <ctime>

// ---- helpers defined in other modules (binary _Z* functions) ----------------
void PacketRewardCard(CPlayer* pPlayer, CCard* pCard);   // card.cpp   @08080a88
void PacketRewardItem(CPlayer* pPlayer, CItem* pItem);   // item.cpp   @0807bdba
char GetCardLevel();                               // card.cpp
char GetCardRank(int);
char GetCardPosition(int);
char GetCardArea();
char GetCardSkill();
int  GetCardCostume();
int  MakeCardCode(int, int, int, int);
int  Random_Random();                              // CRandom::Random() on g_Random

// layout facts this file depends on (verified against the disassembly)
static_assert(offsetof(CCSGameResult, m_nMvpSeq)      == 0x0c, "pResult+0x0c mvp seq");
static_assert(offsetof(CCSGameResult, m_fCurrentTime) == 0x21, "pResult+0x21 game time");
static_assert(offsetof(CCSGameResult, m_cHomeResult)  == 0x25, "pResult+0x25 home result");
static_assert(offsetof(CCSGameResult, m_cAwayResult)  == 0x49, "pResult+0x49 away result");
static_assert(offsetof(CCSGameResult, m_cEachResult)  == 0x6d, "pResult+0x6d each-result[]");
static_assert(sizeof(CEachResult)                     == 0x54, "CEachResult stride 84");
static_assert(offsetof(CEachResult, m_nIsMvp)         == 0x20, "slot+0x20 flags");
static_assert(offsetof(CEachResult, m_nIsLevelUp)     == 0x26, "slot+0x26 level-up flag");
static_assert(offsetof(CEachResult, m_fPilotTime)     == 0x28, "slot+0x28 pilot time");
static_assert(offsetof(CEachResult, m_nPlayCount)     == 0x2c, "slot+0x2c play count");
static_assert(offsetof(CEachResult, m_cPlayerResult)  == 0x2e, "slot+0x2e result[]");

// =============================================================================
// Table helpers (CSV handle API; same lookups the skill/training/ceremony modules use)
// =============================================================================
static int RwRowOfCode(int hTable, int nCode)
{
    for (int i = 0; ; ++i)
    {
        tvar_t* code = Table_GetData(hTable, i, "Code");
        if (code == 0) return -1;
        if (FieldToValue(code) == nCode) return i;
    }
}

// =============================================================================
// CPlayer::IsTransJob @08090c18
//   true  = the player owes no job change for this stage.
//   kind 1: level > 9  and position == 50            -> job change still owed
//   kind 2: level > 19 and position in {10,20,30,50} -> second job change owed
// =============================================================================
bool CPlayer::IsTransJob(int nKind)
{
    if (nKind == 1)
    {
        if (m_cLevel.m_nLevel > 9)
            return m_nPosition != 0x32;
        return true;
    }
    if (nKind == 2)
    {
        if (m_cLevel.m_nLevel > 0x13)
        {
            switch (m_nPosition)
            {
                case 0x0a: case 0x14: case 0x1e: case 0x32: return false;
                default:                                    return true;
            }
        }
        return true;
    }
    return true;
}

// =============================================================================
// CPlayer::GetConsumeItem @0808981a
//   Walks the bag.  A live, equipped item whose code/1000000 == 501 carries up to
//   five option values shaped  AAABBBCC  (A=100, B=501|502, C=percent):
//     501 -> exp boost %, 502 -> point boost %.
// =============================================================================
void CPlayer::GetConsumeItem(int* pExpPercent, int* pPointPercent)
{
    *pExpPercent   = 0;
    *pPointPercent = 0;

    for (size_t i = 0; i < m_vItemList.size(); ++i)
    {
        CItem* pItem = m_vItemList[i];
        if (pItem == 0)                 continue;
        if (pItem->IsEmptyState())      continue;
        if (pItem->m_nEquipKind == 0)   continue;          // +0x08
        if (pItem->m_nCode / 1000000 != 501) continue;

        for (int j = 0; j < 5; ++j)
        {
            int nOpt = pItem->m_nOptionCode[j];            // +0x14..+0x24
            if (nOpt == 0) continue;

            int nHead = nOpt / 100000;
            int nKind = (nOpt - nHead * 100000) / 100;
            int nRate = nOpt - (nOpt / 100) * 100;
            if (nHead != 100) continue;
            if (nKind == 501) *pExpPercent   += nRate;
            if (nKind == 502) *pPointPercent += nRate;
        }
    }
}

// =============================================================================
// CPlayer::GetPointRoomResult @0808af98   (stake rooms: room mode 2)
//   +stake on a win, -stake on a loss, 0 on a draw / uneven teams / short game.
// =============================================================================
int CPlayer::GetPointRoomResult(CCSGameResult* pResult) const
{
    int   nTime = (int)pResult->m_fCurrentTime;
    short nHome = pResult->m_cHomeResult.m_nResult[1];
    short nAway = pResult->m_cAwayResult.m_nResult[1];

    int nOutcome;                                   // 1 win, 2 draw, 3 lose
    if (m_nTeam == 1) nOutcome = (nHome > nAway) ? 1 : 3;
    else              nOutcome = (nHome > nAway) ? 3 : 1;
    if (nHome == nAway) nOutcome = 2;

    bool bValid = true;
    if (nTime <= 0x3b)
        bValid = false;
    else if (m_pRoom->GetTeamAmount(2) + m_pRoom->GetTeamAmount(1) <= 1)
        bValid = false;
    if (!bValid)
        return 0;

    int nOpposite = (m_nTeam == 1) ? 2 : 1;
    if (m_pRoom->GetTeamAmount((int)m_nTeam) != m_pRoom->GetTeamAmount(nOpposite))
        nOutcome = 2;

    int nStake = 0;
    switch (m_pRoom->m_nPointCode)
    {
        case 300: case 500: case 1000: case 1500: case 2000:
            nStake = m_pRoom->m_nPointCode;
            break;
        default:
            break;
    }

    if (nOutcome == 1) return  nStake;
    if (nOutcome == 3) return -nStake;
    return 0;
}

// =============================================================================
// CPlayer::GetMissionPoint @0808aab0
//   Evaluates the room's rolled mission (CMission @room+0x70) for this player.
//   Mission codes 1000..1022; on success the reward lands in *pPoint (kind 12) or
//   *pExp (kind 15).  Outputs are left untouched when not completed.
//   r[] = this player's CResult, own/opp = this team / the other team's CResult.
// =============================================================================
void CPlayer::GetMissionPoint(CCSGameResult* pResult, CEachResult* pEach, int* pExp, int* pPoint)
{
    if (pResult->m_fCurrentTime < 60.0f)
    {
        *pExp   = 0;
        *pPoint = 0;
        return;
    }

    const int nSeq    = m_pRoom->m_cMission.m_nSeq;
    const int nTarget = m_pRoom->m_cMission.m_nCount;
    const int nKind   = (int)m_pRoom->m_cMission.m_nKind;
    const int nReward = m_pRoom->m_cMission.m_nReward;

    const CResult* pOwn = 0;
    const CResult* pOpp = 0;
    if (m_nTeam == 2)      { pOpp = &pResult->m_cHomeResult; pOwn = &pResult->m_cAwayResult; }
    else if (m_nTeam == 1) { pOpp = &pResult->m_cAwayResult; pOwn = &pResult->m_cHomeResult; }
    if (pOwn == 0 || pOpp == 0)
        return;

    const short* r = pEach->m_cPlayerResult.m_nResult;
    bool bDone = false;

    switch (nSeq - 1000)
    {
        case 0:  bDone = (r[1]  >= nTarget); break;
        case 1:  bDone = (r[3]  >= nTarget); break;
        case 2:  bDone = (r[6]  >= nTarget); break;
        case 3:  bDone = (r[7]  >= nTarget); break;
        case 4:  bDone = (r[6] + r[7] >= nTarget); break;
        case 5:  bDone = (r[4]  >= nTarget); break;
        case 6:  bDone = (pOwn->m_nResult[1] >= nTarget); break;
        case 7:  bDone = (pOpp->m_nResult[1] == 0); break;
        case 8:  bDone = (pOpp->m_nResult[1] <= 0); break;
        case 9:  bDone = (pOwn->m_nResult[3] >= nTarget); break;
        case 10: bDone = (pOwn->m_nResult[6] + pOwn->m_nResult[7] >= nTarget); break;
        case 11: bDone = (pOwn->m_nResult[6] >= nTarget); break;
        case 12: bDone = (pOwn->m_nResult[7] >= nTarget); break;
        case 13: bDone = (pOwn->m_nResult[4] >= nTarget); break;
        case 14: bDone = (pOwn->m_nResult[1] >  pOpp->m_nResult[1]); break;
        case 15: bDone = (pOwn->m_nResult[1] >= pOpp->m_nResult[1]); break;
        case 16: bDone = true; break;
        case 17: bDone = (pEach->m_nIsMvp == 1); break;
        case 18:                                    // best r[17] of this team (first max wins)
        {
            int nBest = 0, nBestSeq = 0;
            for (int i = 0; i < 12; ++i)
            {
                const CEachResult& e = pResult->m_cEachResult[i];
                if (e.m_nTeam != m_nTeam) continue;
                int v = e.m_cPlayerResult.m_nResult[17];
                if (v > nBest) { nBest = v; nBestSeq = e.m_nPlayerSeq; }
            }
            bDone = (m_nPlayerSeq == nBestSeq);
            break;
        }
        case 19: bDone = true; break;
        case 20: bDone = true; break;
        case 21:                                    // lowest r[17] of this team
        {
            // quirk preserved: the running minimum is seeded by the first team
            // member seen, so the first member itself never becomes the answer.
            int nLow = 0, nLowSeq = 0;
            for (int i = 0; i < 12; ++i)
            {
                const CEachResult& e = pResult->m_cEachResult[i];
                if (e.m_nTeam != m_nTeam) continue;
                int v = e.m_cPlayerResult.m_nResult[17];
                if (nLow == 0) nLow = v;
                if (v < nLow) { nLow = v; nLowSeq = e.m_nPlayerSeq; }
            }
            bDone = (m_nPlayerSeq == nLowSeq);
            break;
        }
        case 22: bDone = (r[17] >= nTarget); break;
        default: break;
    }

    if (!bDone)
        return;
    if (nKind == 12)      *pPoint = nReward;
    else if (nKind == 15) *pExp   = nReward;
}

// Rounds to IEEE single precision (the binary's fstps).  Needed because on x87 targets an optimising
// compiler may leave the result of a float addition at 80-bit precision.  A volatile round trip is the
// portable way: no compiler flag, and a no-op on SSE and MSVC where floats are already single precision.
static inline float RoundFloat(float v) { volatile float r = v; return r; }

// =============================================================================
// CPlayer::SetLevel @08089d02 - apply one finished match to this player.
// =============================================================================
void CPlayer::SetLevel(CCSGameResult* pResult)
{
    if (m_pRoom == 0)
        return;

    // the binary keeps scanning, so the LAST matching slot wins
    CEachResult* pEach = 0;
    for (int i = 0; i < 12; ++i)
        if (pResult->m_cEachResult[i].m_nPlayerSeq == m_nPlayerSeq)
            pEach = &pResult->m_cEachResult[i];
    if (pEach == 0)
        return;

    pEach->m_nIsMvp = pEach->m_nIsExpItem = pEach->m_nIsPointItem =
        pEach->m_nIsGoldenTime = pEach->m_nIsNumber = pEach->m_nIsEvent = 0;
    pEach->m_nExp   = 0;
    pEach->m_nPoint = 0;

    short nResult = (m_nTeam == 1) ? pResult->m_cHomeResult.m_nResult[0]
                                   : pResult->m_cAwayResult.m_nResult[0];
    if (nResult == 0)
        return;

    // ---- base exp / point from this player's performance ----------------------
    const short* r = pEach->m_cPlayerResult.m_nResult;
    int nActivity = 3 * r[1] + 3 * r[3] + r[6] + r[7] + r[12] + r[15] + 3 * r[16];

    float fExp, fPoint;
    if (nActivity <= 2) { fExp = (float)r[17];          fPoint = (float)r[17];           }
    else                { fExp = (float)r[17] * 2.5f;   fPoint = (float)r[17] * 10.0f;   }

    // ---- running events (percent bonuses) -------------------------------------
    int nExpEvent = 0, nPointEvent = 0;
    int nNow = (int)time(0);
    for (size_t i = 0; i < g_Load.m_vEventList.size(); ++i)
    {
        CEvent* pEvent = g_Load.m_vEventList[i];
        if (pEvent == 0)                       continue;
        if (pEvent->m_nEventType != 1)         continue;
        if (pEvent->m_nStartTime > nNow)       continue;
        if (pEvent->m_nEndTime  <= nNow)       continue;
        if (pEvent->m_nRewardType == 1)        nExpEvent   += pEvent->m_nRewardValue;
        else if (pEvent->m_nRewardType == 2)   nPointEvent += pEvent->m_nRewardValue;
    }
    fExp   = (float)(((long double)nExpEvent   / 100.0L) * (long double)fExp   + (long double)fExp);
    fPoint = (float)(((long double)nPointEvent / 100.0L) * (long double)fPoint + (long double)fPoint);

    // ---- multipliers: fA applies to exp, fB to point --------------------------
    pEach->m_nIsNumber = (char)m_pRoom->GetAthleteAmount();

    static const float kAthleteMod[13] = {
        -0.8f, -0.8f, -0.4f, -0.3f, -0.2f, -0.15f, -0.1f, -0.05f, 0.0f, 0.05f, 0.1f, 0.15f, 0.2f };
    float fA = 1.0f;
    if (m_pRoom->m_nMode == 4)
        fA = RoundFloat(fA + -0.2f);
    else if ((unsigned char)pEach->m_nIsNumber <= 12)
        fA = RoundFloat(fA + kAthleteMod[(unsigned char)pEach->m_nIsNumber]);
    float fB = fA;

    if (pResult->m_nMvpSeq == m_nPlayerSeq)
    {
        fA = RoundFloat(fA + 0.05f);
        fB = RoundFloat(fB + 0.05f);
        pEach->m_nIsMvp = 1;
    }

    int nExpItem = 0, nPointItem = 0;
    GetConsumeItem(&nExpItem, &nPointItem);
    if (nExpItem > 0)
    {
        fA = RoundFloat(fA + (float)((long double)nExpItem / 100.0L));
        pEach->m_nIsExpItem = 1;
    }
    if (nPointItem > 0)
    {
        fB = RoundFloat(fB + (float)((long double)nPointItem / 100.0L));
        pEach->m_nIsPointItem = 1;
    }
    if (fA < 0.0f) fA = 0.0f;
    if (fB < 0.0f) fB = 0.0f;

    int nExp   = (int)((long double)fExp   * (long double)fA);
    int nPoint = (int)((long double)fPoint * (long double)fB);

    // ---- room mission ----------------------------------------------------------
    int nMissionExp = 0, nMissionPoint = 0;
    if (m_pRoom->m_nMission > 0 && fExp > 0.0f)
        GetMissionPoint(pResult, pEach, &nMissionExp, &nMissionPoint);
    nExp   += nMissionExp;
    nPoint += nMissionPoint;

    // ---- match length ----------------------------------------------------------
    const float fTime = pResult->m_fCurrentTime;
    if (fTime < 60.0f)
    {
        nExp = 0;
        nPoint = 0;
    }
    else if (fTime < 300.0f)
    {
        nExp   = (int)((long double)nExp   * (long double)fTime / 300.0L);
        nPoint = (int)((long double)nPoint * (long double)fTime / 300.0L);
    }

    if (fTime >= 60.0f)
    {
        // payout is cut in proportion to m_fPilotTime / game time (field name from the source;
        // the binary only shows a float at slot+0x28 compared against the match time)
        if (pEach->m_fPilotTime > fTime)
        {
            nExp = 0;
            nPoint = 0;
        }
        else
        {
            nExp   -= (int)((long double)nExp   * (long double)pEach->m_fPilotTime / (long double)fTime);
            nPoint -= (int)((long double)nPoint * (long double)pEach->m_fPilotTime / (long double)fTime);
        }
    }

    // ---- stake rooms: the point payout is the stake swing + mission point -------
    if (m_pRoom->m_nMode == 2)
        nPoint = GetPointRoomResult(pResult) + nMissionPoint;

    // ---- apply (reload the wallet/level first: three game servers share the DB) --
    g_Sql.GetLevelField(this);
    g_Sql.GetMoneyField(this);

    if (!IsTransJob(1) || !IsTransJob(2))
    {
        // a pending job change blocks exp; points still count
        m_cMoney.m_nPoint += nPoint;
        pEach->m_nExp   = 0;
        pEach->m_nPoint = nPoint;
    }
    else
    {
        m_cLevel.m_nExp   += nExp;
        m_cMoney.m_nPoint += nPoint;
        pEach->m_nExp   = nExp;
        pEach->m_nPoint = nPoint;
    }
    if (m_cMoney.m_nPoint < 0)
        m_cMoney.m_nPoint = 0;

    pEach->m_nIsLevelUp = CheckLevelUp() ? 1 : 0;
    pEach->m_nLevel     = (short)m_cLevel.m_nLevel;

    if (fTime >= 240.0f)
    {
        ++m_nPlayCount;
        if ((m_nPlayCount % 5) == 0 && m_cLevel.m_nLevel > 0x12 && m_cLevel.m_nLevel <= 0x16)
            RewardCard(0x2be, 8);               // every 5th full match at level 19..22
    }
    pEach->m_nPlayCount = m_nPlayCount;

    g_Sql.UpdateLevelField(this);
    g_Sql.UpdateMoneyField(this);
}

// =============================================================================
// GetCardPositionTrans @08097a10 - roll a card position for a "transfer" card.
// =============================================================================
char GetCardPositionTrans(int nPosition)
{
    switch (nPosition)
    {
        case 10: return (char)(11 + (Random_Random() % 4));
        case 20: return (char)(21 + (Random_Random() % 4));
        case 30: return (char)(31 + (Random_Random() % 3));
        default: return GetCardPosition(20);
    }
}

// =============================================================================
// CPlayer::RewardCard @080900f4
//   code 701 (0x2bd) = random card, 702 (0x2be) = position-transfer card.
//   returns 0 ok, -1 unknown code, -2 DB insert failed.
// =============================================================================
int CPlayer::RewardCard(int nCode, char nBuyKind)
{
    CCard* pCard = new CCard();

    if (nCode == 0x2bd)
    {
        pCard->m_nState    = 1;
        pCard->m_nCardSeq  = 0;
        pCard->m_nEquip1   = 0;
        pCard->m_nEquip2   = 0;
        pCard->m_nEquip3   = 0;
        pCard->m_nLevel    = GetCardLevel();
        pCard->m_nRank     = GetCardRank(-1);
        pCard->m_nPosition = GetCardPosition((int)pCard->m_nLevel);
        pCard->m_nArea     = GetCardArea();
        pCard->m_nSkill    = GetCardSkill();
        pCard->m_nTired    = 0;
        pCard->m_nCostume  = GetCardCostume();
        pCard->m_pad16     = 0;
    }
    else if (nCode == 0x2be)
    {
        pCard->m_nCardSeq  = 0;
        pCard->m_nState    = 1;
        pCard->m_nEquip1   = 0;
        pCard->m_nEquip2   = 0;
        pCard->m_nEquip3   = 0;
        pCard->m_nLevel    = 0;
        pCard->m_nRank     = 0;
        pCard->m_nPosition = GetCardPositionTrans((int)m_nPosition);
        pCard->m_nArea     = 0;
        pCard->m_nSkill    = 0;
        pCard->m_nTired    = 0;
        pCard->m_nCostume  = 0;
    }
    else
    {
        delete pCard;                           // binary leaks it
        return -1;
    }

    pCard->m_nCode = MakeCardCode(nCode, (int)pCard->m_nPosition,
                                  (int)pCard->m_nRank, (int)pCard->m_nLevel);

    pCard->m_nCardSeq = g_Sql.InsertCardField(this, pCard);
    if (pCard->m_nCardSeq < 0)
    {
        pCard->m_nCardSeq = -2;
        PacketRewardCard(this, pCard);          // sends the error and frees pCard
        return -2;
    }
    m_vCardList.push_back(pCard);

    CSale sale;
    memset(&sale, 0, sizeof(sale));
    sale.m_nObjectSeq  = pCard->m_nCardSeq;
    sale.m_nObjectCode = pCard->m_nCode;
    sale.m_nObjectKind = 5;
    sale.m_nBuyKind    = nBuyKind;
    sale.m_nSaleKind   = 5;
    sale.m_nPrice      = 0;
    sale.m_nAmount     = 1;
    g_Sql.InsertSaleLog(this, &sale);

    PacketRewardCard(this, pCard);
    return 0;
}

// =============================================================================
// Quest object granters (called from PacketQuestReward only when UpdateQuest==0).
// Each returns 0 on success, a negative code otherwise; the unknown-table path
// logs "Table Pointer is NULL!" in the binary and returns -4.
// =============================================================================

// CPlayer::RewardItem @0808d792   (-3 bag full, -4 unknown item, -2 DB error)
int CPlayer::RewardItem(int nCode, int nAmount, char nBuyKind)
{
    if (m_vItemList.size() > 0x50)
    {
        CItem* pCarrier = new CItem();          // binary writes through an uninitialised pointer
        pCarrier->m_nItemSeq = -3;
        PacketRewardItem(this, pCarrier);
        return -3;
    }
    if (g_Load.GetItemTable(nCode) == 0)
    {
        CItem* pCarrier = new CItem();
        pCarrier->m_nItemSeq = -4;
        PacketRewardItem(this, pCarrier);
        return -4;
    }

    CItem* pItem = new CItem();
    pItem->m_nState     = 1;                    // +0x28
    pItem->m_nItemSeq   = 0;
    pItem->m_nCode      = nCode;
    pItem->m_nEquipKind = 0;
    pItem->m_nAmount    = (short)nAmount;
    for (int i = 0; i < 5; ++i)
        pItem->m_nOptionCode[i] = 0;

    pItem->m_nItemSeq = g_Sql.InsertItemField(this, pItem);
    if (pItem->m_nItemSeq < 0)
    {
        pItem->m_nItemSeq = -2;
        PacketRewardItem(this, pItem);          // sends the error and frees pItem
        return -2;
    }
    m_vItemList.push_back(pItem);

    CSale sale;
    memset(&sale, 0, sizeof(sale));
    sale.m_nObjectSeq  = pItem->m_nItemSeq;
    sale.m_nObjectCode = pItem->m_nCode;
    sale.m_nObjectKind = 1;
    sale.m_nBuyKind    = nBuyKind;
    sale.m_nSaleKind   = 5;
    sale.m_nPrice      = 0;
    sale.m_nAmount     = nAmount;
    g_Sql.InsertSaleLog(this, &sale);

    PacketRewardItem(this, pItem);
    return 0;
}

// CPlayer::RewardSkill @0808e8a8   (-4 unknown skill, -2 DB error)
int CPlayer::RewardSkill(int nCode, int nBuyKind)
{
    if (RwRowOfCode(g_Load.GetSkillTable(), nCode) < 0)
        return -4;

    CSkill* pSkill = new CSkill();
    pSkill->m_nState     = 1;
    pSkill->m_nSkillSeq  = 0;
    pSkill->m_nCode      = nCode;
    pSkill->m_nEquipKind = 0;                   // not auto-equipped (unlike BuySkill)
    pSkill->m_nLevel     = 1;
    pSkill->m_nSkillSeq  = g_Sql.InsertSkillField(this, pSkill);
    if (pSkill->m_nSkillSeq < 0)
    {
        delete pSkill;
        return -2;
    }
    m_vSkillList.push_back(pSkill);

    CSale sale;
    memset(&sale, 0, sizeof(sale));
    sale.m_nObjectSeq  = pSkill->m_nSkillSeq;
    sale.m_nObjectCode = pSkill->m_nCode;
    sale.m_nObjectKind = 2;
    sale.m_nBuyKind    = (char)nBuyKind;
    sale.m_nSaleKind   = 5;
    sale.m_nPrice      = 0;
    sale.m_nAmount     = 1;
    g_Sql.InsertSaleLog(this, &sale);

    CSCUpdateSkill uc;                          // PacketUpdateSkill @0807c264
    uc.m_nUpdateKind = 1;
    uc.m_nSkillSeq   = pSkill->m_nSkillSeq;
    uc.m_nCode       = pSkill->m_nCode;
    uc.m_nEquipKind  = pSkill->m_nEquipKind;
    uc.m_nLevel      = pSkill->m_nLevel;
    uc.m_nResponse   = 0;
    SendPlayer(this, &uc, (int)uc.m_nResponse);
    return 0;
}

// CPlayer::RewardTraining @0808f1ae   (-4 unknown training, -2 DB error)
//   Quirk preserved: only the level ("Value") is copied from the table; m_nType
//   stays 0, unlike BuyTraining which also stores "Type".
int CPlayer::RewardTraining(int nCode, int nBuyKind)
{
    int hTable = g_Load.GetTrainingTable();
    int nRow   = RwRowOfCode(hTable, nCode);
    if (nRow < 0)
        return -4;

    CTraining* pTraining = new CTraining();
    pTraining->m_nState       = 1;
    pTraining->m_nTrainingSeq = 0;
    pTraining->m_nCode        = nCode;
    pTraining->m_nLevel       = (char)FieldToValue(Table_GetData(hTable, nRow, "Value"));
    pTraining->m_nTrainingSeq = g_Sql.InsertTrainingField(this, pTraining);
    if (pTraining->m_nTrainingSeq < 0)
    {
        delete pTraining;
        return -2;
    }
    m_vTrainingList.push_back(pTraining);

    CSale sale;
    memset(&sale, 0, sizeof(sale));
    sale.m_nObjectSeq  = pTraining->m_nTrainingSeq;
    sale.m_nObjectCode = pTraining->m_nCode;
    sale.m_nObjectKind = 4;
    sale.m_nBuyKind    = (char)nBuyKind;
    sale.m_nSaleKind   = 5;
    sale.m_nPrice      = 0;
    sale.m_nAmount     = 1;
    g_Sql.InsertSaleLog(this, &sale);

    CSCUpdateTraining uc;                       // PacketUpdateTraining @0807c62e
    uc.m_nUpdateKind  = 1;
    uc.m_nTrainingSeq = pTraining->m_nTrainingSeq;
    uc.m_nCode        = pTraining->m_nCode;
    uc.m_nLevel       = pTraining->m_nLevel;
    uc.m_nResponse    = 0;
    SendPlayer(this, &uc, (int)uc.m_nResponse);
    return 0;
}

// CPlayer::RewardCeremony @0808fcc2   (-4 unknown ceremony, -2 DB error)
int CPlayer::RewardCeremony(int nCode, int nBuyKind)
{
    if (RwRowOfCode(g_Load.GetCeremonyTable(), nCode) < 0)
        return -4;

    CCeremony* pCeremony = new CCeremony();
    pCeremony->m_nState       = 1;
    pCeremony->m_nCeremonySeq = 0;
    pCeremony->m_nCode        = nCode;
    pCeremony->m_nEquipKind   = 0;
    pCeremony->m_nCeremonySeq = g_Sql.InsertCeremonyField(this, pCeremony);
    if (pCeremony->m_nCeremonySeq < 0)
    {
        delete pCeremony;
        return -2;
    }
    m_vCeremonyList.push_back(pCeremony);

    CSale sale;
    memset(&sale, 0, sizeof(sale));
    sale.m_nObjectSeq  = pCeremony->m_nCeremonySeq;
    sale.m_nObjectCode = pCeremony->m_nCode;
    sale.m_nObjectKind = 3;
    sale.m_nBuyKind    = (char)nBuyKind;
    sale.m_nSaleKind   = 5;
    sale.m_nPrice      = 0;
    sale.m_nAmount     = 1;
    g_Sql.InsertSaleLog(this, &sale);

    CSCUpdateCeremony uc;                       // PacketUpdateCeremony @0807c7f4
    uc.m_nUpdateKind  = 1;
    uc.m_nCeremonySeq = pCeremony->m_nCeremonySeq;
    uc.m_nCode        = pCeremony->m_nCode;
    uc.m_nEquipKind   = pCeremony->m_nEquipKind;
    uc.m_nResponse    = 0;
    SendPlayer(this, &uc, (int)uc.m_nResponse);
    return 0;
}
