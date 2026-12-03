#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>
#include <math.h>

MYMODCFG(local.advancedmelee, AdvancedMeleeAI, 1.0, user)

// Dificuldade: 1 = Hard, 2 = Expert, 3 = Nightmare
#define DIFFICULTY        2
#define MAX_FIGHTERS      12
#define STAMINA_MAX       100.0f
#define DODGE_CD_MS       1400
#define DECISION_CD_MS    240

typedef uint8_t (*Bool1_t)(void*);
typedef void*   (*GetPad_t)(int);
typedef int     (*GetRef_t)(void*);
typedef void    (*CtrlFight_t)(void*, void*, int8_t);

static Bool1_t IsAlive;
static GetPad_t GetPad;
static Bool1_t GetMeleeAtk;
static GetRef_t GetPedRef;
static CtrlFight_t ControlFight;
static uint32_t* g_timeMs = nullptr;

static void* g_lastPlayer = nullptr;
static uint32_t g_lastAtkMs = 0, g_prevTime = 0;
static int g_spamCount = 0;
static bool g_playerAtkNow = false, g_wasAtk = false;

// Estilos: 0=Brigao, 1=Boxeador, 2=Defensivo, 3=Tecnico, 4=Experiente
struct Fighter {
    int ref;
    uint8_t style;
    float stamina;
    uint32_t lastUpdate, lastDodge, counterUntil, blockUntil;
    int8_t comboIdx;
};
static Fighter g_f[MAX_FIGHTERS];

static void GetPos(void* e, float* o) {
    uint8_t* m = *(uint8_t**)((uint8_t*)e + 0x14);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)((uint8_t*)e + 4);
    o[0] = p[0]; o[1] = p[1]; o[2] = p[2];
}

static Fighter* GetFighter(void* ped, uint32_t now) {
    int ref = GetPedRef(ped);
    Fighter* oldest = &g_f[0];
    for(int i = 0; i < MAX_FIGHTERS; ++i) {
        if(g_f[i].ref == ref) return &g_f[i];
        if(!g_f[i].ref) { oldest = &g_f[i]; break; }
        if(g_f[i].lastUpdate < oldest->lastUpdate) oldest = &g_f[i];
    }
    oldest->ref = ref;
    oldest->style = (uint8_t)(ref % 5);
    oldest->stamina = STAMINA_MAX;
    oldest->lastUpdate = now;
    oldest->lastDodge = 0;
    oldest->counterUntil = 0;
    oldest->blockUntil = 0;
    oldest->comboIdx = 1;

    static const uint8_t gtaStyles[5] = { 7, 5, 4, 6, 16 };
    *(uint8_t*)((uint8_t*)ped + 0x71C) = gtaStyles[oldest->style];
    return oldest;
}

static void UpdateStamina(Fighter* f, uint32_t now) {
    if(now <= f->lastUpdate) return;
    float dt = (float)(now - f->lastUpdate) * 0.001f;
    if(dt > 1.0f) dt = 1.0f;
    f->lastUpdate = now;

    float regen = (f->stamina < 25.0f) ? 7.5f : 14.0f;
    if(now < f->blockUntil) regen = -6.0f;
    f->stamina += regen * dt;
    if(f->stamina > STAMINA_MAX) f->stamina = STAMINA_MAX;
    if(f->stamina < 0.0f) f->stamina = 0.0f;
}

static void PerformDodge(void* ped, void* target, Fighter* f, uint32_t now, bool backOnly) {
    if(now - f->lastDodge < DODGE_CD_MS || f->stamina < 18.0f) return;
    float pPos[3], tPos[3]; GetPos(ped, pPos); GetPos(target, tPos);
    float dx = pPos[0] - tPos[0], dy = pPos[1] - tPos[1];
    float len = sqrtf(dx*dx + dy*dy);
    if(len < 0.01f) return;
    dx /= len; dy /= len;

    float* vel = (float*)((uint8_t*)ped + 0x44);
    if(backOnly || ((now ^ (uint32_t)f->ref) & 1)) {
        vel[0] += dx * 0.14f; vel[1] += dy * 0.14f;
    } else {
        float dir = ((now >> 2) & 1) ? 1.0f : -1.0f;
        vel[0] += (-dy * dir * 0.13f) + dx * 0.04f;
        vel[1] += ( dx * dir * 0.13f) + dy * 0.04f;
    }
    f->stamina -= 18.0f;
    f->lastDodge = now;
}

DECL_HOOKv(BeHitWhileBlocking, void* self, void* victim, void* attacker, int8_t hitLvl, int8_t a4)
{
    BeHitWhileBlocking(self, victim, attacker, hitLvl, a4);
    if(!g_lastPlayer || !victim || victim == g_lastPlayer || attacker != g_lastPlayer) return;
    if(!IsAlive(victim)) return;

    uint32_t now = *g_timeMs;
    Fighter* f = GetFighter(victim, now);
    UpdateStamina(f, now);
    f->stamina -= 10.0f;
    if(f->stamina < 0.0f) f->stamina = 0.0f;
    f->counterUntil = now + 900;
}

DECL_HOOKv(ChooseAttackAI, void* self, void* ped)
{
    if(!g_lastPlayer || !ped || ped == g_lastPlayer || !IsAlive(ped)) {
        ChooseAttackAI(self, ped);
        return;
    }

    uint32_t now = *g_timeMs;
    Fighter* f = GetFighter(ped, now);
    UpdateStamina(f, now);

    float pPos[3], cPos[3]; GetPos(ped, pPos); GetPos(g_lastPlayer, cPos);
    float dx = cPos[0] - pPos[0], dy = cPos[1] - pPos[1], dz = cPos[2] - pPos[2];
    float dist2 = dx*dx + dy*dy + dz*dz;
    if(dist2 > 12.0f) { ChooseAttackAI(self, ped); return; }

    uint32_t roll = (now ^ (uint32_t)f->ref ^ (uint32_t)(dist2 * 100.0f)) % 100;
    int defBonus = (DIFFICULTY == 1) ? 10 : ((DIFFICULTY == 2) ? 20 : 32);
    int spamBonus = (g_spamCount >= 3) ? (DIFFICULTY * 12) : 0;

    // 1) Contra-ataque apos bloqueio bem sucedido
    if(now < f->counterUntil && f->stamina >= 14.0f && dist2 <= 5.5f) {
        f->counterUntil = 0;
        f->stamina -= 14.0f;
        int8_t atk = (int8_t)(1 + (roll % 3));
        ControlFight(self, g_lastPlayer, atk);
        return;
    }

    // 2) Reacao defensiva quando CJ ataca perto
    if(g_playerAtkNow && dist2 <= 6.2f && f->stamina >= 12.0f) {
        int blockChance = defBonus + spamBonus;
        if(f->style == 2) blockChance += 22;
        else if(f->style == 1 || f->style == 3) blockChance += 12;
        else if(f->style == 4) blockChance += 18;
        if(blockChance > 72) blockChance = 72; // nunca 100% impossivel

        if((int)roll < blockChance) {
            if(f->style != 0 && (roll & 1) && f->stamina >= 18.0f && now - f->lastDodge >= DODGE_CD_MS) {
                PerformDodge(ped, g_lastPlayer, f, now, f->style == 2);
            } else {
                f->blockUntil = now + 750;
                ControlFight(self, g_lastPlayer, 4);
            }
            return;
        }
    }

    // 3) NPC cansado recua para recuperar resistencia
    if(f->stamina < 22.0f) {
        if(dist2 <= 4.5f && now - f->lastDodge >= DODGE_CD_MS) PerformDodge(ped, g_lastPlayer, f, now, true);
        ControlFight(self, g_lastPlayer, 4);
        f->blockUntil = now + 450;
        return;
    }

    // 4) Ataque variado conforme estilo
    if(now - f->lastUpdate < DECISION_CD_MS && f->style != 0) {
        ChooseAttackAI(self, ped);
        return;
    }

    int8_t cmd = f->comboIdx;
    f->comboIdx = (int8_t)((f->comboIdx % 3) + 1);
    if(f->style == 0 && (roll % 4 == 0)) cmd = 3;
    else if(f->style == 2 && (roll % 3 == 0)) cmd = 4;
    else if(f->style == 4 && g_spamCount >= 3 && (roll % 3 == 0)) cmd = 4;

    if(cmd == 4) f->blockUntil = now + 600;
    else f->stamina -= 12.0f;

    ControlFight(self, g_lastPlayer, cmd);
}

DECL_HOOKv(PlayerPed_ProcessControl, void* self)
{
    PlayerPed_ProcessControl(self);
    uint32_t now = *g_timeMs;
    if(self != g_lastPlayer || now < g_prevTime) {
        g_lastPlayer = self; g_prevTime = now; g_spamCount = 0;
        for(int i = 0; i < MAX_FIGHTERS; ++i) g_f[i].ref = 0;
        return;
    }
    g_prevTime = now;

    void* pad = GetPad(0);
    bool atk = pad && GetMeleeAtk(pad);
    g_playerAtkNow = atk;

    if(atk && !g_wasAtk) {
        if(now - g_lastAtkMs <= 950) ++g_spamCount;
        else g_spamCount = 1;
        g_lastAtkMs = now;
    } else if(now - g_lastAtkMs > 2200) {
        g_spamCount = 0;
    }
    g_wasAtk = atk;
}

#define SYM(v, t, n) if(!(v = (t)aml->GetSym(h, n))) return
extern "C" void OnModLoad()
{
    void* h = aml->GetLibHandle("libGTASA.so"); if(!h) return;
    SYM(IsAlive, Bool1_t, "_ZNK4CPed7IsAliveEv");
    SYM(GetPad, GetPad_t, "_ZN4CPad6GetPadEi");
    SYM(GetMeleeAtk, Bool1_t, "_ZN4CPad14GetMeleeAttackEv");
    SYM(GetPedRef, GetRef_t, "_ZN6CPools9GetPedRefEP4CPed");
    SYM(ControlFight, CtrlFight_t, "_ZN16CTaskSimpleFight12ControlFightEP7CEntitya");
    SYM(g_timeMs, uint32_t*, "_ZN6CTimer22m_snTimeInMillisecondsE");

    HOOKSYM(BeHitWhileBlocking, h, "_ZN16CTaskSimpleFight18BeHitWhileBlockingEP4CPedS1_aa");
    HOOKSYM(ChooseAttackAI, h, "_ZN16CTaskSimpleFight14ChooseAttackAIEP4CPed");
    HOOKSYM(PlayerPed_ProcessControl, h, "_ZN10CPlayerPed14ProcessControlEv");
}
