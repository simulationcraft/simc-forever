#pragma once

#include "player/player.hpp"
#include "player/actor_target_data.hpp"

struct mage_t;

// Debuff sul bersaglio: Fire Vulnerability (Improved Scorch, 22959) e Winter's Chill (12579).
struct mage_td_t final : public actor_target_data_t
{
  struct debuffs_t
  {
    buff_t* fire_vulnerability = nullptr;  // 22959: +3% fire damage taken per stack, max 5, 30s
    buff_t* winters_chill      = nullptr;  // 12579: max 5 stacks, 15s, consumed by Cone of Cold
  } debuff;

  mage_td_t( player_t& target, mage_t& p );
};

// Forward declaration for APL talent checks
struct mage_t final : public player_t
{
  mage_t( sim_t* sim, util::string_view name, race_e r = RACE_NONE ) :
    player_t( sim, MAGE, name, r ) {}

  resource_e primary_resource() const override { return RESOURCE_MANA; }

  action_t* create_action( util::string_view name, util::string_view options_str ) override;
  void init_action_list() override;
  void init_items() override;
  void init_base_stats() override;
  void init_spells() override;
  void create_buffs() override;
  void init_special_effects() override;
  void reset() override;
  double composite_mana_regen_while_casting() const override;

  target_specific_t<mage_td_t> target_data;

  mage_td_t* get_target_data( player_t* target ) const override
  {
    assert( target );
    mage_td_t*& td = target_data[ target ];
    if ( !td )
      td = new mage_td_t( *target, const_cast<mage_t&>( *this ) );
    return td;
  }

  struct
  {
    spell_ranks_t arcane_brilliance;
    spell_ranks_t arcane_intellect;
    spell_ranks_t evocation;
    spell_ranks_t fireball;
    spell_ranks_t frostbolt;
    spell_ranks_t scorch;
    spell_ranks_t fire_blast;
    spell_ranks_t frost_nova;
    spell_ranks_t cone_of_cold;
    spell_ranks_t blast_wave;
    spell_ranks_t arcane_explosion;
    spell_ranks_t flamestrike;
    spell_ranks_t blizzard;
    spell_ranks_t arcane_missiles;
    spell_ranks_t frostfire_bolt;
    spell_ranks_t arcane_blast;
    spell_ranks_t arcane_wrath;
    spell_ranks_t pyroblast;
    spell_ranks_t ice_lance;
    spell_ranks_t ignite;
    spell_ranks_t mage_armor;
  } rank;

  struct
  {
    player_talent_t talent_arcane_concentration;
    player_talent_t talent_arcane_power;
    player_talent_t talent_presence_of_mind;
    player_talent_t talent_arcane_blast;
    player_talent_t talent_missile_barrage;
    player_talent_t talent_combustion;
    player_talent_t talent_heating_up;
    player_talent_t talent_ice_lance;
    player_talent_t talent_pyroblast;
    player_talent_t talent_master_of_elements;
    player_talent_t talent_cold_snaps;
    player_talent_t talent_ice_shards;
    player_talent_t talent_critical_mass;
    player_talent_t talent_fingers_of_frost;
    player_talent_t talent_winters_chill;
    player_talent_t talent_ice_barrier;
    player_talent_t talent_shatter;
    player_talent_t talent_improved_scorch;
    player_talent_t talent_ice_shock;
    player_talent_t talent_fire_power;  // 11124: +1/2/3% danno di fuoco per effetto di fuoco sul bersaglio (max 4)
    buff_t* clearcasting = nullptr;
    buff_t* presence_of_mind = nullptr;
    buff_t* arcane_power = nullptr;
    buff_t* heating_up = nullptr;
    buff_t* hot_streak = nullptr;
    buff_t* fingers_of_frost = nullptr;
    buff_t* missile_barrage = nullptr;      // 400589: next Arcane Missiles channel shorter and free
    buff_t* arcane_blast_stacks = nullptr;  // Stacking buff da spell 400573 (Intellect+spell dmg)
    buff_t* combustion = nullptr;
    buff_t* shatter_crit = nullptr;   // Shatter crit bonus buff
    buff_t* ice_barrier = nullptr;    // Ice Barrier absorb buff
    buff_t* mage_armor = nullptr;     // Mage Armor (6117/22782/22783): effect 2, rigenerazione durante il lancio
    player_talent_t talent_ignite;    // Ignite talent (11119) — grants the DoT mechanic
    action_t* ignite_spell_action = nullptr;  // residual Ignite DoT (spell 412538), created in init_spells()
    int32_t consecutive_fire_crits = 0;  // Hot Streak: consecutive fire crits (reset by non-crit)
    bool combustion_active = false;      // Combustion (11129) active until n fire crits
    int32_t combustion_stacks = 0;       // +10% fire crit per fire hit, max 10 (spell 28682)
    int32_t combustion_crits_left = 0;   // non-periodic fire crits remaining before Combustion ends
    int32_t fingers_of_frost_charges = 0;
    timespan_t last_fingers_of_frost_refresh = timespan_t::min();
  } buff;

  // Mana gems (Conjure Mana Ruby/Citrine/Jade/Agate): una carica per gemma a inizio combattimento
  // (come WoWSims: conjured prima del pull). Ordine d'uso: Ruby, Citrine, Jade, Agate.
  static constexpr size_t NUM_MANA_GEMS = 4;
  int32_t mana_gem_charges[ NUM_MANA_GEMS ] = { 1, 1, 1, 1 };

  // Shatter: +crit vs Frozen targets (computed from talent rank)
  double shatter_crit_value() const;

  // Frozen status: true solo quando Fingers of Frost è up (match WoWSims isFrozen)
  bool is_frozen() const;

  // Improved Scorch: Fire Vulnerability debuff stack count per target
  // Index: 0 = no debuff array (not taken), otherwise target-specific
  // For single-target sims, use improved_scorch_stacks()[0]
  int32_t& improved_scorch_stacks();

  // Frostbite: chance to Freeze targets on Chill effects (15%/rank)
  double frostbite_freeze_chance() const;

  // Explicit rotation spec override (bypasses talent detection).
  // Set via "rotation=" option. Valid values: fire, frost, arcane.
  std::string rotation = "";

  // Spec from profile "spec=" option (frost/fire/arcane).
  // Used to determine rotation when class_talents=all loads all traits.
  std::string spec = "";

  // Sorcerer's Regalia (set 1671, riedizione del Dungeon Set 2): pezzi indossati, contati in init_items().
  // I bonus non hanno righe in item_set_bonus di SimC: si applicano qui come in WoWSims (items_sets.go).
  int sorcerers_regalia_pieces = 0;
  void proc_sudden_insight();

  void proc_clearcasting();
  void proc_heating_up( const action_state_t* s );
  void proc_master_of_elements( double mana_base );
  void proc_frostbite( player_t* target );
  void proc_improved_scorch( player_t* target );
  void proc_missile_barrage( bool arcane_blast );
  void proc_winters_chill( player_t* target );
  void trigger_fingers_of_frost();
  void apply_ignite( player_t* target, double crit_amount );
  void fire_damage_impact( action_t* a, action_state_t* s );
  double combustion_crit_bonus() const;
  double fire_power_multiplier( player_t* target ) const;
  double heating_up_cast_multiplier() const;

  void apply_frostbite_debuff( player_t* target );
};
