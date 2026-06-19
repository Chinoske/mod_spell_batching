#include "Chat.h"
#include "Player.h"
#include "PlayerScript.h"
#include "ScriptMgr.h"
#include "SpellBatchManager.h"
#include "WorldScript.h"

class mod_spell_batching_worldscript : public WorldScript
{
public:
    mod_spell_batching_worldscript() : WorldScript("mod_spell_batching_worldscript") { }

    void OnAfterConfigLoad(bool reload) override
    {
        sSpellBatchMgr->LoadConfig(reload);
    }

    void OnUpdate(uint32 diff) override
    {
        sSpellBatchMgr->Update(diff);
    }
};

class mod_spell_batching_playerscript : public PlayerScript
{
public:
    mod_spell_batching_playerscript() : PlayerScript("mod_spell_batching_playerscript") { }

    void OnPlayerLogin(Player* player) override
    {
        if (!sSpellBatchMgr->IsEnabled())
            return;

        ChatHandler(player->GetSession()).PSendSysMessage(
            "|cff00CCFF[Spell Batching]|r Este servidor utiliza spell batching al estilo Vanilla (ventana de %ums). "
            "Los hechizos dentro de la misma ventana resuelven simultaneamente: "
            "kills mutuos, Polymorph cruzado y Counterspell simultaneo son posibles.",
            sSpellBatchMgr->GetWindowMs());
    }

    // Discard any pending spells when a player disconnects to prevent ghost casts.
    void OnPlayerLogout(Player* player) override
    {
        sSpellBatchMgr->ClearPlayerQueue(player->GetGUID());
    }
};

void Addmod_spell_batchingScripts()
{
    new mod_spell_batching_worldscript();
    new mod_spell_batching_playerscript();
}
