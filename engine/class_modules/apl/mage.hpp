#pragma once

#include "player/player.hpp"
#include "class_modules/sc_mage.hpp"

#include <string>

namespace mage_apl
{
std::string potion( const player_t* );
std::string flask( const player_t* );
std::string food( const player_t* );
std::string rune( const player_t* );
std::string temporary_enchant( const player_t* );

void mage( player_t* p );
}  // namespace mage_apl
