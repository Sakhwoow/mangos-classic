/*
 * This file is part of the CMaNGOS Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include "Chat/ChatBridge.h"
#include "Chat/Channel.h"
#include "Chat/ChannelMgr.h"
#include "Chat/Chat.h"
#include "Config/Config.h"
#include "Database/DatabaseEnv.h"
#include "Entities/Player.h"
#include "Globals/ObjectMgr.h"
#include "Server/WorldSession.h"
#include "Social/SocialMgr.h"
#include "Util/Util.h"

#include <cstdlib>
#include <set>
#include <sstream>

namespace
{
    constexpr uint32 POLL_INTERVAL_MS = 1000;
    constexpr size_t MAX_SENDER_LENGTH = 20;
    constexpr size_t MAX_TEXT_LENGTH = 255;

    // A channel line carries no name, the client asks for it by guid. The outside sources have guids of their own, far
    // above any character. The client caches names by guid between sessions: never give a number to another source.
    constexpr uint32 SOURCE_GUID_BASE = 0xFFFF0000;

    enum Source : uint32
    {
        SOURCE_LAUNCHER = 0,
        SOURCE_VK       = 1,
        SOURCE_TELEGRAM = 2,
        SOURCE_FORUM    = 3,
        SOURCE_PVE      = 4,
        SOURCE_HC       = 5,
        SOURCE_X1       = 6,
        SOURCE_X3       = 7,
        SOURCE_X5       = 8,
        SOURCE_TEST     = 9,
        SOURCE_LEGION   = 10,
        SOURCE_KEEPER   = 11,
        SOURCE_COUNT
    };

    struct SourceLabel
    {
        char const* src;                                    // value of chat_bridge_in.src, nullptr: taken from the sender
        char const* label;
        char const* color;
    };

    SourceLabel const SOURCES[SOURCE_COUNT] =
    {
        { nullptr,  "Лаунчер",           "ffd100" },
        { nullptr,  "ВКонтакте",         "7ba3d6" },
        { nullptr,  "Telegram",          "2aabee" },
        { "forum",  "Форум",             "ff9f40" },
        { "pve",    "Forever PvE",       "8fd460" },
        { "hc",     "Forever HC",        "ff6b5b" },
        { "x1",     "WotLK Classic x1",  "ffffff" },
        { "x3",     "WotLK TBC x3",      "ff8fcb" },
        { "x5",     "WotLK x5",          "4fe3a5" },
        { "tst",    "WotLK Test",        "ff4040" },
        { "leg",    "Legion",            "ffe14d" },
        { "keeper", "Хранитель Азерота", "5ec8ff" },
    };

    uint32 pollTimeLeft = 0;
    bool polling = false;

    bool IsWorldGeneralEnabled()
    {
        static bool const enabled = sConfig.GetBoolDefault("Chat.WorldGeneral.Enable", false);
        return enabled;
    }

    bool IsBridgeEnabled()
    {
        static bool const enabled = sConfig.GetBoolDefault("Chat.Bridge.Enable", false);
        return enabled && IsWorldGeneralEnabled();
    }

    std::string const& GeneralName()
    {
        static std::string const name = sConfig.GetStringDefault("Chat.WorldGeneral.Name", "Общий");
        return name;
    }

    std::wstring Lower(std::string const& text)
    {
        std::wstring wide;
        Utf8toWStr(text, wide);
        wstrToLower(wide);
        return wide;
    }

    // "Общий - Элвиннский лес", "General - Elwynn Forest" and so on. The server has only the English channel names, so
    // the Russian ones cannot be told from ChatChannels.dbc.
    bool IsGeneralChannel(std::string const& channelName)
    {
        std::wstring const name = Lower(channelName);
        for (std::wstring const& base : { Lower(GeneralName()), Lower("Общий"), Lower("General") })
        {
            if (name == base)
                return true;

            if (name.compare(0, base.size(), base) != 0)
                continue;

            std::wstring const rest = name.substr(base.size());
            if (rest.compare(0, 3, L" - ") == 0 || rest.compare(0, 2, L": ") == 0)
                return true;
        }

        return false;
    }

    bool IsRealPlayer(Player const* player)
    {
        return player && player->isRealPlayer();
    }

    // one manager for both factions with cross-faction channels, else one per faction
    std::vector<ChannelMgr*> Managers()
    {
        std::vector<ChannelMgr*> managers;
        for (Team team : { ALLIANCE, HORDE })
        {
            ChannelMgr* mgr = channelMgr(team);
            if (mgr && (managers.empty() || managers.back() != mgr))
                managers.push_back(mgr);
        }

        return managers;
    }

    // calls action once for every real player in the General channels of a manager, with the channel they are in
    template<class Action>
    void ForEachListener(ChannelMgr const& mgr, std::set<ObjectGuid>& done, Action action)
    {
        for (auto const& entry : mgr.GetChannels())
        {
            Channel const* channel = entry.second;
            if (!IsGeneralChannel(channel->GetName()))
                continue;

            std::vector<ObjectGuid> members;
            channel->GetMemberGuids(members);
            for (ObjectGuid const& guid : members)
            {
                Player* listener = sObjectMgr.GetPlayer(guid);
                if (IsRealPlayer(listener) && done.insert(guid).second)
                    action(listener, channel);
            }
        }
    }

    // WoW chat escapes (|c colours, |H links, |T textures) would let outside users fake item links: no '|' at all
    std::string Clean(std::string const& text, size_t maxLength)
    {
        std::string out;
        for (char c : text)
        {
            if (c == '|')
                c = '/';
            else if (c == '\r' || c == '\n' || c == '\t')
                c = ' ';
            out += c;
        }
        if (utf8length(out) > maxLength)
            utf8truncate(out, maxLength);

        return out;
    }

    // «Общий» can sit in a chat window of its own that shows no system messages (the player's saved chat settings). A system
    // line would land in another window for such a player, so they get a channel message instead.
    bool KeepsGeneralApart(Player const* player)
    {
        std::istringstream settings(player->GetSession()->GetAccountData(PER_CHARACTER_CHAT_CACHE)->Data);
        bool inWindow = false, inMessages = false, inChannels = false;
        bool visible = false, hasGeneral = false, hasSystem = false;
        bool apart = false, together = false;

        for (std::string line; std::getline(settings, line); )
        {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                line.pop_back();

            if (line.rfind("WINDOW ", 0) == 0)
            {
                inWindow = true;
                inMessages = inChannels = visible = hasGeneral = hasSystem = false;
            }
            else if (!inWindow)
                continue;
            else if (line == "SHOWN 1" || (line.rfind("DOCKED ", 0) == 0 && line != "DOCKED 0"))
                visible = true;
            else if (line == "MESSAGES")
                inMessages = true;
            else if (line == "CHANNELS")
                inChannels = true;
            else if (line == "END")
            {
                if (inMessages || inChannels)
                    inMessages = inChannels = false;
                else
                {
                    inWindow = false;
                    if (visible && hasGeneral)
                        (hasSystem ? together : apart) = true;
                }
            }
            else if (inMessages && line == "SYSTEM")
                hasSystem = true;
            else if (inChannels && (line == GeneralName() || line == "General"))
                hasGeneral = true;
            else if (line.rfind("ZONECHANNELS ", 0) == 0 && (std::strtoull(line.c_str() + 13, nullptr, 10) & 1))
                hasGeneral = true;
        }

        return apart && !together;
    }

    // A message that did not come from this world: "[1. Общий][ВКонтакте] Name: text", the same on every realm.
    void Post(std::string const& sender, std::string const& text, std::string const& src, bool gm)
    {
        // "vk:Name" and "tg:Name" come from the VKontakte and Telegram chats; src names the other sources
        std::string who = sender;
        uint32 source = SOURCE_LAUNCHER;
        if (who.compare(0, 3, "vk:") == 0)
        {
            who.erase(0, 3);
            source = SOURCE_VK;
        }
        else if (who.compare(0, 3, "tg:") == 0)
        {
            who.erase(0, 3);
            source = SOURCE_TELEGRAM;
        }
        else
        {
            for (uint32 i = 0; i < SOURCE_COUNT; ++i)
                if (SOURCES[i].src && src == SOURCES[i].src)
                    source = i;
        }

        std::string name = Clean(who, MAX_SENDER_LENGTH);
        if (gm && name.compare(0, 3, "GM ") == 0)
            name.erase(0, 3);

        std::string const body = Clean(text, MAX_TEXT_LENGTH);
        if (name.empty() || body.empty())
            return;

        SourceLabel const& label = SOURCES[source];

        // line is the usual view, a system message. message is what follows "[source]:" in a channel message, for those
        // who keep General in a window of its own. The Keeper of Azeroth is shown by name only.
        std::string line = "|cffffc0c0[1. " + GeneralName() + "]|r|cff" + label.color + "[" + label.label + "]|r";
        std::string message;
        if (source == SOURCE_KEEPER)
        {
            line += "|cffffc0c0: " + body + "|r";
            message = body;
        }
        else if (gm)
        {
            line += " |cff5ec8ffGM " + name + ":|r |cffffc0c0" + body + "|r";
            message = "|cff5ec8ffGM " + name + ":|r " + body;
        }
        else
        {
            line += " |cffffc0c0" + name + ": " + body + "|r";
            message = name + ": " + body;
        }

        WorldPacket system;
        ChatHandler::BuildChatPacket(system, CHAT_MSG_SYSTEM, line.c_str());

        std::set<ObjectGuid> done;
        for (ChannelMgr* mgr : Managers())
        {
            ForEachListener(*mgr, done, [&](Player* listener, Channel const* channel)
            {
                if (!KeepsGeneralApart(listener))
                {
                    listener->GetSession()->SendPacket(system);
                    return;
                }

                std::string const channelName = channel->GetName();
                WorldPacket data;
                ChatHandler::BuildChatPacket(data, CHAT_MSG_CHANNEL, message.c_str(), LANG_UNIVERSAL, CHAT_TAG_NONE,
                    ObjectGuid(HIGHGUID_PLAYER, SOURCE_GUID_BASE + source), label.label, ObjectGuid(), "", channelName.c_str());
                listener->GetSession()->SendPacket(data);
            });
        }
    }

    void QueueGameMessage(Player const* player, std::string message)
    {
        std::string name = player->GetName();
        CharacterDatabase.escape_string(name);
        CharacterDatabase.escape_string(message);
        CharacterDatabase.PExecute("INSERT INTO chat_bridge_out (sent_at, guid, account, name, race, class, team, level, message) "
                                   "VALUES (UNIX_TIMESTAMP(), %u, %u, '%s', %u, %u, %u, %u, '%s')",
                                   player->GetGUIDLow(), player->GetSession()->GetAccountId(), name.c_str(), uint32(player->getRace()),
                                   uint32(player->getClass()), uint32(player->GetTeam() == HORDE ? 1 : 0), player->GetLevel(),
                                   message.c_str());
    }

    void OnIncoming(QueryResult* result, uint32 /*unused*/)
    {
        polling = false;
        if (!result)
            return;

        uint64 lastId = 0;
        do
        {
            Field* fields = result->Fetch();
            lastId = fields[0].GetUInt64();
            Post(fields[1].GetCppString(), fields[2].GetCppString(), fields[3].GetCppString(), fields[4].GetUInt8() != 0);
        } while (result->NextRow());

        delete result;

        // the rows are gone as soon as they are posted
        CharacterDatabase.PExecute("DELETE FROM chat_bridge_in WHERE id <= " UI64FMTD, lastId);
    }
}

void ChatBridge::RelayGameMessage(Player* player, Channel const* origin, char const* text, uint32 lang)
{
    if (!IsWorldGeneralEnabled() || lang == LANG_ADDON || !IsRealPlayer(player) || !IsGeneralChannel(origin->GetName()))
        return;

    if (ChannelMgr* mgr = channelMgr(player->GetTeam()))
    {
        // the zone the line was said in has heard it already
        std::vector<ObjectGuid> members;
        origin->GetMemberGuids(members);
        std::set<ObjectGuid> done(members.begin(), members.end());

        ForEachListener(*mgr, done, [&](Player* listener, Channel const* channel)
        {
            if (listener->GetSocial()->HasIgnore(player->GetObjectGuid()))
                return;

            std::string const channelName = channel->GetName();
            WorldPacket data;
            ChatHandler::BuildChatPacket(data, CHAT_MSG_CHANNEL, text, LANG_UNIVERSAL, player->GetChatTag(),
                player->GetObjectGuid(), player->GetName(), ObjectGuid(), "", channelName.c_str(),
                player->GetHonorRankInfo().rank);
            listener->GetSession()->SendPacket(data);
        });
    }

    if (IsBridgeEnabled())
        QueueGameMessage(player, text);
}

bool ChatBridge::GetSourceName(ObjectGuid guid, std::string& name)
{
    if (!guid.IsPlayer() || guid.GetCounter() < SOURCE_GUID_BASE || guid.GetCounter() - SOURCE_GUID_BASE >= SOURCE_COUNT)
        return false;

    name = SOURCES[guid.GetCounter() - SOURCE_GUID_BASE].label;
    return true;
}

void ChatBridge::Update(uint32 diff)
{
    if (!IsBridgeEnabled())
        return;

    if (pollTimeLeft > diff)
    {
        pollTimeLeft -= diff;
        return;
    }

    pollTimeLeft = POLL_INTERVAL_MS;

    if (polling)
        return;

    polling = CharacterDatabase.AsyncPQuery(&OnIncoming, uint32(0),
        "SELECT id, sender, message, src, gm FROM chat_bridge_in ORDER BY id LIMIT 50");
}
