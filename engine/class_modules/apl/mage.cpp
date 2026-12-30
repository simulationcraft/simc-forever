#include "class_modules/apl/mage.hpp"

#include "player/action_priority_list.hpp"
#include "player/player.hpp"

#include "item/item.hpp"
#include "sim/sim.hpp"

namespace mage_apl
{
std::string potion( const player_t* )
{
  return "disabled";
}

std::string flask( const player_t* )
{
  return "disabled";
}

std::string food( const player_t* )
{
  return "disabled";
}

std::string rune( const player_t* )
{
  return "disabled";
}

std::string temporary_enchant( const player_t* )
{
  return "disabled";
}

// ---------------------------------------------------------------------------
// Fire rotation, nell'ordine di WoWSims deepFire.apl.json: Evocation quando il mana non basta per
// Pyroblast, Pyroblast con Heating Up a 3, Fire Blast, Scorch per tenere Fire Vulnerability (meno di 5 stack
// o meno di 5s), Combustion con Fire Vulnerability a 5, Arcane Blast per tenere attiva la carica arcana,
// Arcane Missiles con Missile Barrage, Fireball se Fire Blast non torna pronto prima della fine del lancio,
// altrimenti Scorch.
// ---------------------------------------------------------------------------
void fire_rotation( action_priority_list_t* default_, mage_t* m )
{
  if ( !m )
    return;

  default_->add_action( "evocation,if=mana<action.pyroblast.cost" );

  // Pyroblast — con Heating Up a 3 stack (la condizione e' in ready())
  if ( m->buff.talent_heating_up.ok() )
    default_->add_action( "pyroblast" );

  default_->add_action( "fire_blast" );

  // Scorch — Fire Vulnerability sotto 5 stack o con meno di 5s (la condizione e' in ready())
  if ( m->buff.talent_improved_scorch.ok() )
    default_->add_action( "scorch,maintain_vulnerability=1" );

  // Combustion — con Fire Vulnerability a 5 stack (la condizione e' in ready())
  if ( m->buff.talent_combustion.ok() )
    default_->add_action( "combustion" );

  // Arcane Blast — tiene attiva la carica arcana (400573) quando manca o scade prima della fine del lancio
  if ( m->find_talent_spell( talent_tree::CLASS, 400574 ).ok() )
    default_->add_action(
        "arcane_blast,if=!buff.arcane_blast_stacks.up|buff.arcane_blast_stacks.remains<action.arcane_blast.cast_time" );

  // Arcane Missiles — solo con Missile Barrage attivo
  if ( m->buff.talent_missile_barrage.ok() )
    default_->add_action( "arcane_missiles,if=buff.missile_barrage.up" );

  // Fireball — solo se Fire Blast non torna pronto durante il lancio
  default_->add_action( "fireball,if=cooldown.fire_blast.remains>=action.fireball.cast_time" );

  // Scorch — riempitivo mentre Fire Blast sta per tornare pronto
  default_->add_action( "scorch" );
}

// ---------------------------------------------------------------------------
// Frost rotation (ordine di WoWSims frost): Cono del Gelo a 5 stack di Winter's Chill,
// Ice Lance con Fingers of Frost, Frostbolt filler.
// ---------------------------------------------------------------------------
void frost_rotation( action_priority_list_t* default_, mage_t* m )
{
  if ( !m )
    return;

  // Evocation — mana recovery quando <10% (come WoWSims: major cooldown mana)
  default_->add_action( "evocation,if=mana.pct<10" );

  // Cold Snap — resetta cooldown frost quando disponibile (usare strategicamente)
  if ( m->buff.talent_cold_snaps.ok() )
    default_->add_action( "cold_snap,if=cooldown.cold_snap.up" );

  // Ice Barrier — scudo assorbente quando disponibile
  if ( m->buff.talent_ice_barrier.ok() )
    default_->add_action( "ice_barrier,if=cooldown.ice_barrier.up" );

  // Cono del Gelo — solo con Winter's Chill a 5 stack (la condizione e' in ready())
  if ( m->buff.talent_winters_chill.ok() )
    default_->add_action( "cone_of_cold" );

  // Ice Lance — quando il bersaglio è Frozen (FoF)
  if ( m->buff.talent_ice_lance.ok() )
    default_->add_action( "ice_lance,if=buff.fingers_of_frost.up" );

  // Frostbolt — main cast
  default_->add_action( "frostbolt" );
}

// ---------------------------------------------------------------------------
// Arcane rotation (ordine di WoWSims arcane): Evocation sotto 10% mana, Arcane Power,
// Presence of Mind prima di Arcane Wrath, Arcane Missiles con Missile Barrage,
// Arcane Wrath sul cooldown, Fire Blast, Arcane Blast filler.
// ---------------------------------------------------------------------------
void arcane_rotation( action_priority_list_t* default_, mage_t* m )
{
  if ( !m )
    return;

  // Evocation — mana recovery quando <= 10%
  default_->add_action( "evocation,if=mana.pct<=10" );

  // Arcane Power — +30% danno e +30% costo per 15s. WoWSims (arcane.apl.json): le cooldown partono
  // solo quando Missile Barrage e' attivo o Arcane Wrath e' pronto.
  if ( m->buff.talent_arcane_power.ok() )
    default_->add_action( "arcane_power,if=cooldown.arcane_power.up&(buff.missile_barrage.up|cooldown.arcane_wrath.up)" );

  // Presence of Mind — il prossimo incantesimo con cast < 10s diventa istantaneo (usato su Arcane Wrath)
  if ( m->buff.talent_presence_of_mind.ok() )
    default_->add_action( "presence_of_mind,if=cooldown.arcane_wrath.up" );

  // Arcane Missiles — solo con Missile Barrage attivo (proc di Arcane Blast / Arcane Wrath)
  if ( m->buff.talent_missile_barrage.ok() )
    default_->add_action( "arcane_missiles,if=buff.missile_barrage.up" );

  // Arcane Wrath — sul cooldown (6s)
  default_->add_action( "arcane_wrath" );

  // Fire Blast — sul cooldown quando disponibile
  default_->add_action( "fire_blast,if=cooldown.fire_blast.up" );

  // Arcane Blast — filler principale (stack DBC 400573: +12% Int SP e +100% costo per stack)
  default_->add_action( "arcane_blast" );
}

// ---------------------------------------------------------------------------
// Shared cooldowns: potion, flask, food, rune, temporary_enchant
// ---------------------------------------------------------------------------
void shared_cooldowns( action_priority_list_t* default_ )
{
  // Potion — usa quando mana < 50%
  default_->add_action( "potion,if=mana.pct<50" );
}

// ---------------------------------------------------------------------------
// Main entry point — routes to spec-specific rotation
// ---------------------------------------------------------------------------
void mage( player_t* p )
{
  action_priority_list_t* precombat = p->get_action_priority_list( "precombat" );
  action_priority_list_t* default_  = p->get_action_priority_list( "default" );

  // Precombat: Arcane Intellect buff (Intelletto +3, 1h durata).
  // Attenzione all'override per evitare double-application con
  // player_t::parse_raid_buffs() che gia' applica l'arcane_intellect raid buff.
  if ( p->sim->overrides.arcane_intellect != 0 )
    precombat->add_action( "arcane_intellect" );

  // Mage Armor (dal livello 34): armatura di default di WoWSims, +50% rigenerazione durante il lancio
  if ( p->true_level >= 34 )
    precombat->add_action( "mage_armor" );

  // Snapshot stats before rotation
  precombat->add_action( "snapshot_stats" );

  // Check via debug_cast<mage_t*> to avoid modifying player_t base class
  auto m = debug_cast<mage_t*>( p );

  // Wand (Shoot): attacco automatico con l'arma ranged, se presente (sparo perso mentre si lancia)
  if ( p->equipped_weapons[ SLOT_RANGED ].type != WEAPON_NONE )
    default_->add_action( "shoot" );

  // Mana gems (Ruby > Citrine > Jade > Agate): usate quando il mana ci sta (mana + ripristino <= max)
  default_->add_action( "mana_gem" );

  // Robe of the Archmage (14152): on-use 18385 Replenish Mana, 500 mana +-50% (max 750), cooldown 5 min.
  // Usata quando il mana mancante e' almeno il massimo ripristino, cosi' non se ne spreca. Azione del modulo
  // (robe_of_the_archmage_t in sc_mage.cpp), non use_item: vedi il commento li'.
  if ( p->items[ SLOT_CHEST ].parsed.data.id == 14152 )
    default_->add_action( "robe_of_the_archmage,if=mana.deficit>=750" );

  // Routing: determina la rotazione in base allo spec attivo.
  //
  // Priorità di detection (ordine critico):
  //   1) spec=frost/fire/arcane dal profilo (maggior controllo dell'utente)
  //   2) rotation= esplicito (name detection in init_spells) → sovrascrive se presente
  //   3) Frost talents (ice_lance, fingers_of_frost) → frost
  //   4) Fire talents (combustion, heating_up) → fire
  //   5) Arcane talents (arcane_power, arcane_blast) → arcane
  //   6) Default: frost (il più comune per un Mago generico non specializzato)
  std::string spec = "frost";  // Default: frost (più comune, frostbolt filler)
  if ( m )
  {
    // 1) spec=frost/fire/arcane dal profilo → priorità massima
    if ( m->spec == "fire" || m->spec == "fuoco" )
      spec = "fire";
    else if ( m->spec == "frost" || m->spec == "gelo" )
      spec = "frost";
    else if ( m->spec == "arcane" )
      spec = "arcane";

    // 2) rotation= esplicito (name detection in init_spells) → sovrascrive spec
    else if ( m->rotation == "arcane" || m->rotation == "arcano" )
      spec = "arcane";
    else if ( m->rotation == "fire" || m->rotation == "fuoco" )
      spec = "fire";
    else if ( m->rotation == "frost" || m->rotation == "gelo" )
      spec = "frost";

    // 3) Solo se né spec né rotation sono impostati, usa talent detection
    else if ( m->buff.talent_ice_lance.ok() || m->buff.talent_fingers_of_frost.ok() )
      spec = "frost";
    else if ( m->buff.talent_combustion.ok() || m->buff.talent_heating_up.ok() )
      spec = "fire";
    else if ( m->buff.talent_arcane_power.ok() || m->buff.talent_arcane_blast.ok() )
      spec = "arcane";
  }

  // Spec-specific rotation
  if ( spec == "fire" )
  {
    fire_rotation( default_, m );
  }
  else if ( spec == "frost" )
  {
    frost_rotation( default_, m );
  }
  else
  {
    arcane_rotation( default_, m );
  }

  // Shared cooldowns (potion, etc.)
  shared_cooldowns( default_ );
}
}  // namespace mage_apl
