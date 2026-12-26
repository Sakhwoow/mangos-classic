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

#ifndef _CHAT_BRIDGE_H
#define _CHAT_BRIDGE_H

#include "Common.h"
#include "Entities/ObjectGuid.h"

class Channel;
class Player;

/*
 * One General channel for the whole world and its bridge to the outside chats.
 *
 * Chat.WorldGeneral.Enable: what a real player says in the General of one zone is heard in the General of every zone.
 * The client keeps its own zone channels, only the lines travel between them. Bots stay local to their zone.
 * Chat.Bridge.Enable: those lines are written to characters.chat_bridge_out, and the rows the chat service puts into
 * characters.chat_bridge_in are shown in General.
 */
namespace ChatBridge
{
    // a line just said in a channel: nothing happens unless it is a real player in a General
    void RelayGameMessage(Player* player, Channel const* origin, char const* text, uint32 lang);

    // the name behind the sender of an outside line; false for the guid of a character
    bool GetSourceName(ObjectGuid guid, std::string& name);

    void Update(uint32 diff);
}

#endif
