#include "global.h"
#if WASM
#include "mod/mod_config.h"
#include "mod/mod_mp_events.h"
#include "mod/mod_mp_ghost.h"
#include "mod/mod_mp_link.h"
#include "mod/mod_nuzlocke.h"
#include "mod/mod_randomizer.h"
#include "data.h"
#include "event_data.h"
#include "field_message_box.h"
#include "main.h"
#include "palette.h"
#include "pokemon.h"
#include "pokemon_storage_system.h"
#include "save.h"
#include "script.h"
#include "string_util.h"
#include "task.h"
#include "constants/species.h"
#include "constants/characters.h"
#include "battle.h"
#include "battle_main.h"
#include "item.h"
#include "pokemon_summary_screen.h"
#include "constants/battle.h"
#include "constants/items.h"
#include "constants/moves.h"

#define OUT_QUEUE_LEN 16
#define IN_QUEUE_LEN 8

void ModMpStartTradeScene(u8 partyIndex); // trade.c

struct ModMpInEvent gModMpInStage;

static struct ModMpOutEvent sOut[OUT_QUEUE_LEN];
static u8 sOutHead, sOutLen;
static struct ModMpOutEvent sOutCurrent;

static struct ModMpInEvent sIn[IN_QUEUE_LEN];
static u8 sInHead, sInLen;

static bool8 sWildBlocked;
static u32 sTradeSceneSeq;    // a trade scene is running for this event; finish it back in the field
static bool8 sMessageActive;

static const u8 sText_SoulKill[] = _("{STR_VAR_1}\p{STR_VAR_2} was released\nby the SOUL LINK…\p");
static const u8 sText_SoulKillLast[] = _("{STR_VAR_1}\p{STR_VAR_2} was your last POKéMON.\nYour SOUL LINK run is over.\p");
static const u8 sText_RunOver[] = _("{STR_VAR_1}\pThe SOUL LINK run is over,\nbut you can keep playing.\p");
static const u8 sText_TradeArrived[] = _("{STR_VAR_1} sent over\n{STR_VAR_2}!\p");

// ---------------------------------------------------------------- outbound

static struct ModMpOutEvent *PushOut(u8 type)
{
    struct ModMpOutEvent *e;
    if (sOutLen == OUT_QUEUE_LEN)
    {
        // Drop the oldest; the host drains every frame, so this only happens if it isn't listening.
        sOutHead = (sOutHead + 1) % OUT_QUEUE_LEN;
        sOutLen--;
    }
    e = &sOut[(sOutHead + sOutLen) % OUT_QUEUE_LEN];
    sOutLen++;
    memset(e, 0, sizeof(*e));
    e->type = type;
    e->nickname[0] = EOS;
    e->speciesName[0] = EOS;
    return e;
}

static void FillMon(struct ModMpOutEvent *e, struct Pokemon *mon)
{
    u8 name[POKEMON_NAME_BUFFER_SIZE];
    e->pid = GetMonData(mon, MON_DATA_PERSONALITY);
    e->species = GetMonData(mon, MON_DATA_SPECIES);
    GetMonData(mon, MON_DATA_NICKNAME, name);
    name[POKEMON_NAME_LENGTH] = EOS;
    StringCopy(e->nickname, name);
    if (e->species < NUM_SPECIES)
        StringCopy(e->speciesName, gSpeciesNames[e->species]);
}

struct ModMpOutEvent *ModMpPopOutEvent(void)
{
    if (sOutLen == 0)
        return NULL;
    sOutCurrent = sOut[sOutHead];
    sOutHead = (sOutHead + 1) % OUT_QUEUE_LEN;
    sOutLen--;
    return &sOutCurrent;
}

void ModMpEventsOnEncounter(u8 result, u16 mapsec, struct Pokemon *mon)
{
    struct ModMpOutEvent *e = PushOut(MOD_MPEV_ENCOUNTER);
    e->result = result;
    e->key = mapsec;
    if (mon != NULL && result == MOD_MPEV_RESULT_CAUGHT)
        FillMon(e, mon);
}

void ModMpEventsOnGiveMon(struct Pokemon *mon)
{
    struct ModSave *save = ModGetSave();
    struct ModMpOutEvent *e;

    if (save != NULL && !(save->mpFlags & MOD_MPF_STARTER_REPORTED))
    {
        save->mpFlags |= MOD_MPF_STARTER_REPORTED;
        e = PushOut(MOD_MPEV_STARTER);
    }
    else
    {
        e = PushOut(MOD_MPEV_GIFT);
        e->key = (gSaveBlock1Ptr->location.mapGroup << 8) | gSaveBlock1Ptr->location.mapNum;
    }
    e->result = MOD_MPEV_RESULT_CAUGHT;
    FillMon(e, mon);
}

void ModMpEventsOnDeath(struct Pokemon *mon)
{
    FillMon(PushOut(MOD_MPEV_DEATH), mon);
}

void ModMpEventsOnWipe(void)
{
    PushOut(MOD_MPEV_WIPE);
}

// ---------------------------------------------------------------- inbound

bool8 ModMpQueueInEvent(void)
{
    if (sInLen == IN_QUEUE_LEN)
        return FALSE;
    sIn[(sInHead + sInLen) % IN_QUEUE_LEN] = gModMpInStage;
    sInLen++;
    return TRUE;
}

u32 ModMpInQueueLength(void)
{
    return sInLen + (sTradeSceneSeq != 0);
}

u32 ModMpLastSeq(void)
{
    struct ModSave *save = ModGetSave();
    return save != NULL ? save->mpLastSeq : 0;
}

void ModMpSetWildBlocked(u32 blocked)
{
    sWildBlocked = blocked != 0;
}

bool8 ModMpWildBlocked(void)
{
    return sWildBlocked;
}

// Where a Pokémon with this personality is: party slot 0..5, 100 + box * IN_BOX_COUNT + pos, or -1.
static s32 FindPid(u32 pid)
{
    s32 i, box, pos;
    for (i = 0; i < PARTY_SIZE; i++)
        if (GetMonData(&gPlayerParty[i], MON_DATA_SPECIES) != SPECIES_NONE && GetMonData(&gPlayerParty[i], MON_DATA_PERSONALITY) == pid)
            return i;
    for (box = 0; box < TOTAL_BOXES_COUNT; box++)
        for (pos = 0; pos < IN_BOX_COUNT; pos++)
            if (GetBoxMonDataAt(box, pos, MON_DATA_SPECIES) != SPECIES_NONE && GetBoxMonDataAt(box, pos, MON_DATA_PERSONALITY) == pid)
                return 100 + box * IN_BOX_COUNT + pos;
    return -1;
}

static void RemoveAt(s32 where)
{
    if (where < 0)
        return;
    if (where < PARTY_SIZE)
    {
        ZeroMonData(&gPlayerParty[where]);
        CompactPartySlots();
        CalculatePlayerPartyCount();
    }
    else
    {
        where -= 100;
        ZeroBoxMonAt(where / IN_BOX_COUNT, where % IN_BOX_COUNT);
    }
}

static u32 UsablePartyCount(void)
{
    u32 i, n = 0;
    for (i = 0; i < PARTY_SIZE; i++)
        if (GetMonData(&gPlayerParty[i], MON_DATA_SPECIES) != SPECIES_NONE && !GetMonData(&gPlayerParty[i], MON_DATA_IS_EGG))
            n++;
    return n;
}

static void Commit(u32 seq)
{
    struct ModSave *save = ModGetSave();
    if (save == NULL)
        return;
    if (seq > save->mpLastSeq)
        save->mpLastSeq = seq;
    TrySavingData(SAVE_NORMAL);
}

// Field input stops being processed while the controls are locked, so the message is closed
// (and the controls handed back) by a task rather than from ModMpTryApplyEvents().
static void Task_CloseMessage(u8 taskId)
{
    if (!IsFieldMessageBoxHidden())
        return;
    HideFieldMessageBox();
    UnlockPlayerFieldControls();
    sMessageActive = FALSE;
    DestroyTask(taskId);
}

static void ShowMessage(const u8 *template)
{
    StringExpandPlaceholders(gStringVar4, template);
    ShowFieldMessage(gStringVar4);
    LockPlayerFieldControls();
    sMessageActive = TRUE;
    CreateTask(Task_CloseMessage, 80);
}

static void ApplyKill(struct ModMpInEvent *ev)
{
    struct ModSave *save = ModGetSave();
    s32 where = FindPid(ev->pid);
    u8 name[POKEMON_NAME_BUFFER_SIZE];

    if (where < 0)
    {
        Commit(ev->seq);
        return;
    }
    if (where < PARTY_SIZE)
        GetMonData(&gPlayerParty[where], MON_DATA_NICKNAME, name);
    else
        GetBoxMonData(GetBoxedMonPtr((where - 100) / IN_BOX_COUNT, (where - 100) % IN_BOX_COUNT), MON_DATA_NICKNAME, name);
    name[POKEMON_NAME_LENGTH] = EOS;
    ModAsciiToGameString(gStringVar1, (const char *)ev->text, 40);
    StringCopy_Nickname(gStringVar2, name);

    if (where < PARTY_SIZE && UsablePartyCount() <= 1)
    {
        // Releasing the last Pokémon would leave the player stuck; the run ends instead.
        if (save != NULL)
            save->runState = MOD_RUN_FAILED;
        Commit(ev->seq);
        ShowMessage(sText_SoulKillLast);
        return;
    }
    RemoveAt(where);
    if (save != NULL && save->deaths < 0xFFFF)
        save->deaths++;
    Commit(ev->seq);
    ShowMessage(sText_SoulKill);
}

static void ApplyRunOver(struct ModMpInEvent *ev)
{
    struct ModSave *save = ModGetSave();
    if (save != NULL)
        save->runState = MOD_RUN_FAILED;
    ModAsciiToGameString(gStringVar1, (const char *)ev->text, 40);
    Commit(ev->seq);
    ShowMessage(sText_RunOver);
}

static void ApplyTrade(struct ModMpInEvent *ev)
{
    struct Pokemon *incoming = (struct Pokemon *)ev->mon;
    s32 ours = FindPid(ev->pid2);
    s32 theirs = FindPid(ev->pid);
    u8 name[POKEMON_NAME_BUFFER_SIZE];

    if (theirs >= 0)
    {
        // Already applied (a reload of a save made after the trade, or a repeat).
        RemoveAt(ours);
        Commit(ev->seq);
        return;
    }
    if (ours >= 0 && ours < PARTY_SIZE)
    {
        // Run the game's own trade scene: it swaps gPlayerParty[ours] with gEnemyParty[0] and
        // handles trade evolutions. We commit once we're back in the field.
        gEnemyParty[0] = *incoming;
        sTradeSceneSeq = ev->seq;
        ModMpStartTradeScene(ours);
        return;
    }
    RemoveAt(ours);
    GiveMonToPlayer(incoming);
    ModAsciiToGameString(gStringVar1, (const char *)ev->text, 20);
    GetMonData(incoming, MON_DATA_NICKNAME, name);
    name[POKEMON_NAME_LENGTH] = EOS;
    StringCopy_Nickname(gStringVar2, name);
    Commit(ev->seq);
    ShowMessage(sText_TradeArrived);
}

bool8 ModMpTryApplyEvents(void)
{
    struct ModMpInEvent ev;

    if (sMessageActive)
    {
        if (FuncIsActiveTask(Task_CloseMessage))
            return TRUE;
        // The task was cleared with the rest (a map load, a battle): nothing is left to close.
        sMessageActive = FALSE;
    }
    if (ModMpTryStartGhostBattle() || ModMpTryStartLinkBattle())
        return TRUE;
    if (sTradeSceneSeq)
    {
        u32 seq = sTradeSceneSeq;
        sTradeSceneSeq = 0;
        Commit(seq);
        return FALSE;
    }
    while (sInLen)
    {
        ev = sIn[sInHead];
        sInHead = (sInHead + 1) % IN_QUEUE_LEN;
        sInLen--;
        if (ev.seq <= ModMpLastSeq())
            continue;
        switch (ev.type)
        {
        case MOD_MPIN_KILL: ApplyKill(&ev); break;
        case MOD_MPIN_RUN_OVER: ApplyRunOver(&ev); break;
        case MOD_MPIN_TRADE: ApplyTrade(&ev); break;
        default: Commit(ev.seq); break;
        }
        // Returning TRUE locks the controls, so only do it when something will unlock them:
        // a message on screen or the trade scene. Events applied silently just carry on.
        if (sMessageActive || sTradeSceneSeq)
            return TRUE;
    }
    return FALSE;
}

// ---------------------------------------------------------------- introspection

static struct ModMpMonInfo sInfo;
static struct Pokemon sExport;

struct ModMpMonInfo *ModMpMonInfo(u32 where)
{
    struct Pokemon *mon;
    u8 name[POKEMON_NAME_BUFFER_SIZE];

    if (where >= PARTY_SIZE)
        return NULL;
    mon = &gPlayerParty[where];
    memset(&sInfo, 0, sizeof(sInfo));
    sInfo.species = GetMonData(mon, MON_DATA_SPECIES);
    if (sInfo.species == SPECIES_NONE)
        return NULL;
    sInfo.pid = GetMonData(mon, MON_DATA_PERSONALITY);
    sInfo.level = GetMonData(mon, MON_DATA_LEVEL);
    if (GetMonData(mon, MON_DATA_IS_EGG)) sInfo.flags |= 1;
    if (ModNuzlockeMonIsDead(mon)) sInfo.flags |= 2;
    if (GetMonData(mon, MON_DATA_HELD_ITEM)) sInfo.flags |= 4;
    if (IsMonShiny(mon)) sInfo.flags |= 8;
    GetMonData(mon, MON_DATA_NICKNAME, name);
    name[POKEMON_NAME_LENGTH] = EOS;
    StringCopy(sInfo.nickname, name);
    if (sInfo.species < NUM_SPECIES)
    {
        StringCopy(sInfo.speciesName, gSpeciesNames[sInfo.species]);
        sInfo.types[0] = gSpeciesInfo[sInfo.species].types[0];
        sInfo.types[1] = gSpeciesInfo[sInfo.species].types[1];
    }
    return &sInfo;
}

static struct ModMpMonDetail sDetail;

struct ModMpMonDetail *ModMpMonDetail(u32 where)
{
    static const u8 statIds[5] = {MON_DATA_ATK, MON_DATA_DEF, MON_DATA_SPEED, MON_DATA_SPATK, MON_DATA_SPDEF};
    struct Pokemon *mon;
    u32 i, status, exp;
    u16 species;
    u8 level, gender, ppBonuses;

    if (where >= PARTY_SIZE)
        return NULL;
    mon = &gPlayerParty[where];
    species = GetMonData(mon, MON_DATA_SPECIES);
    if (species == SPECIES_NONE || species >= NUM_SPECIES)
        return NULL;
    memset(&sDetail, 0, sizeof(sDetail));
    sDetail.hp = GetMonData(mon, MON_DATA_HP);
    sDetail.maxHp = GetMonData(mon, MON_DATA_MAX_HP);
    for (i = 0; i < 5; i++)
        sDetail.stats[i] = GetMonData(mon, statIds[i]);

    status = GetMonData(mon, MON_DATA_STATUS);
    if (status & STATUS1_TOXIC_POISON) sDetail.status = 6;
    else if (status & STATUS1_SLEEP) sDetail.status = 1;
    else if (status & STATUS1_POISON) sDetail.status = 2;
    else if (status & STATUS1_BURN) sDetail.status = 3;
    else if (status & STATUS1_FREEZE) sDetail.status = 4;
    else if (status & STATUS1_PARALYSIS) sDetail.status = 5;

    sDetail.nature = GetNature(mon);
    gender = GetMonGender(mon);
    sDetail.gender = gender == MON_MALE ? 0 : gender == MON_FEMALE ? 1 : 2;

    level = GetMonData(mon, MON_DATA_LEVEL);
    if (level < MAX_LEVEL)
    {
        u32 from = gExperienceTables[gSpeciesInfo[species].growthRate][level];
        u32 to = gExperienceTables[gSpeciesInfo[species].growthRate][level + 1];
        exp = GetMonData(mon, MON_DATA_EXP);
        if (to > from && exp >= from)
            sDetail.expPercent = exp >= to ? 100 : ((exp - from) * 100) / (to - from);
    }

    ppBonuses = GetMonData(mon, MON_DATA_PP_BONUSES);
    for (i = 0; i < MAX_MON_MOVES; i++)
    {
        u16 move = GetMonData(mon, MON_DATA_MOVE1 + i);
        if (move == MOVE_NONE || move >= MOVES_COUNT)
            continue;
        sDetail.moves[i] = move;
        sDetail.pp[i] = GetMonData(mon, MON_DATA_PP1 + i);
        sDetail.maxPp[i] = CalculatePPWithBonus(move, ppBonuses, i);
        sDetail.moveType[i] = gBattleMoves[move].type;
        sDetail.movePower[i] = gBattleMoves[move].power;
        sDetail.moveAccuracy[i] = gBattleMoves[move].accuracy;
        StringCopy(sDetail.moveNames[i], gMoveNames[move]);
    }
    StringCopy(sDetail.abilityName, gAbilityNames[GetMonAbility(mon)]);
    sDetail.item = GetMonData(mon, MON_DATA_HELD_ITEM);
    if (sDetail.item != ITEM_NONE)
        CopyItemName(sDetail.item, sDetail.itemName);
    return &sDetail;
}

static struct ModDexEntry sDex;

u32 ModDexSpeciesCount(void)
{
    return NUM_SPECIES;
}

struct ModDexEntry *ModDexEntry(u32 species)
{
    const u16 *learnset;
    u32 i;

    memset(&sDex, 0, sizeof(sDex));
    if (species == SPECIES_NONE || species >= NUM_SPECIES || !ModSpeciesIsValid(species))
        return &sDex;
    sDex.valid = TRUE;
    StringCopy(sDex.name, gSpeciesNames[species]);
    sDex.types[0] = gSpeciesInfo[species].types[0];
    sDex.types[1] = gSpeciesInfo[species].types[1];
    learnset = gLevelUpLearnsets[species];
    for (i = 0; learnset != NULL && learnset[i] != 0xFFFF && sDex.moveCount < MOD_DEX_MAX_MOVES; i++)
    {
        u16 move = learnset[i] & 0x01FF;
        struct ModDexMove *out;
        if (move == MOVE_NONE || move >= MOVES_COUNT)
            continue;
        out = &sDex.moves[sDex.moveCount++];
        out->level = learnset[i] >> 9;
        out->type = gBattleMoves[move].type;
        out->power = gBattleMoves[move].power;
        out->accuracy = gBattleMoves[move].accuracy;
        out->move = move;
        StringCopy(out->name, gMoveNames[move]);
    }
    return &sDex;
}

static struct ModDexMoveInfo sDexMove;

struct ModDexMoveInfo *ModDexMoveInfo(u32 move)
{
    const u8 *text;
    u32 i;

    memset(&sDexMove, 0, sizeof(sDexMove));
    sDexMove.description[0] = EOS;
    if (move == MOVE_NONE || move >= MOVES_COUNT)
        return &sDexMove;
    sDexMove.pp = gBattleMoves[move].pp;
    sDexMove.effectChance = gBattleMoves[move].secondaryEffectChance;
    sDexMove.target = gBattleMoves[move].target;
    sDexMove.priority = gBattleMoves[move].priority;
    sDexMove.flags = gBattleMoves[move].flags;
    text = gMoveDescriptionPointers[move - 1];
    for (i = 0; i < sizeof(sDexMove.description) - 1 && text[i] != EOS; i++)
        sDexMove.description[i] = text[i] == CHAR_NEWLINE ? CHAR_SPACE : text[i];
    sDexMove.description[i] = EOS;
    return &sDexMove;
}

extern const struct Evolution gEvolutionTable[][EVOS_PER_MON];
static struct ModDexEvo sDexEvos[EVOS_PER_MON];

struct ModDexEvo *ModDexEvolutions(u32 species)
{
    u32 i;

    memset(sDexEvos, 0, sizeof(sDexEvos));
    if (species == SPECIES_NONE || species >= NUM_SPECIES)
        return sDexEvos;
    for (i = 0; i < EVOS_PER_MON; i++)
    {
        const struct Evolution *evo = &gEvolutionTable[species][i];
        if (evo->method == 0 || evo->targetSpecies == SPECIES_NONE || evo->targetSpecies >= NUM_SPECIES)
            continue;
        sDexEvos[i].method = evo->method;
        sDexEvos[i].param = evo->param;
        sDexEvos[i].target = evo->targetSpecies;
        if ((evo->method == EVO_ITEM || evo->method == EVO_TRADE_ITEM) && evo->param != ITEM_NONE && evo->param < ITEMS_COUNT)
        {
            u8 name[ITEM_NAME_LENGTH + 2];
            CopyItemName(evo->param, name);
            name[13] = EOS;
            StringCopy(sDexEvos[i].itemName, name);
        }
    }
    return sDexEvos;
}

u32 ModDexFamilyRoot(u32 species)
{
    if (species == SPECIES_NONE || species >= NUM_SPECIES)
        return 0;
    return ModSpeciesFamilyRoot(species);
}

struct Pokemon *ModMpExportMon(u32 where)
{
    if (where >= PARTY_SIZE || GetMonData(&gPlayerParty[where], MON_DATA_SPECIES) == SPECIES_NONE)
        return NULL;
    sExport = gPlayerParty[where];
    return &sExport;
}
#endif
