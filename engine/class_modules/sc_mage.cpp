// ==========================================================================
// Dedmonwakeen's DPS-DPM Simulator.
// Send questions to natehieter@gmail.com
// ==========================================================================

#include "simulationcraft.hpp"
#include "action/parse_effects.hpp"
#include "action/dbc_proc_callback.hpp"
#include "action/residual_action.hpp"

#include "class_modules/apl/mage.hpp"
#include "sim/cooldown.hpp"

namespace {

struct mage_module_t : public module_t
{
  mage_module_t() : module_t( MAGE ) {}

  player_t* create_player( sim_t* sim, util::string_view name, race_e r = RACE_NONE ) const override
  {
    auto p = new mage_t( sim, name, r );
    return p;
  }

  bool valid() const override { return true; }

  void register_hotfixes() const override {}

  void register_actor_initializers( sim_t* ) const override {}
};

template <class Base>
struct mage_action_t : public parse_action_effects_t<Base>
{
private:
  using ab = parse_action_effects_t<Base>;

public:
  using base_t = mage_action_t<Base>;

  template <typename... Args>
  mage_action_t( Args&&... args ) : ab( std::forward<Args>( args )... ) {}

  // Fire damage hooks run at impact (correct timing for travel-time spells):
  // Ignite (fire crit) and Combustion (fire hit stacks / crit counter).
  void impact( action_state_t* s ) override
  {
    ab::impact( s );
    p()->fire_damage_impact( this, s );

    // Presence of Mind: consumato dal prossimo incantesimo con tempo di lancio < 10s (non canalizzato).
    if ( !this->channeled && this->base_execute_time > 0_ms && this->base_execute_time < 10_s &&
         p()->buff.presence_of_mind && p()->buff.presence_of_mind->up() )
      p()->buff.presence_of_mind->expire();
  }

  // Combustion: +10% fire crit chance per stack while the buff is active.
  // Shatter: +crit (17/33/50%, talento 11170) contro bersagli Frozen (FoF attivo).
  double composite_crit_chance() const override
  {
    double c = ab::composite_crit_chance();
    if ( dbc::is_school( this->get_school(), SCHOOL_FIRE ) )
      c += p()->combustion_crit_bonus();
    if ( p()->buff.talent_shatter.ok() && p()->is_frozen() )
      c += p()->shatter_crit_value();
    return c;
  }

  // Arcane Charges (400573): +12% dell'Intelletto come danno da incantesimi per stack, su tutti gli incantesimi.
  double composite_total_spell_power() const override
  {
    double sp = ab::composite_total_spell_power();
    auto ac   = p()->buff.arcane_blast_stacks;
    if ( ac && ac->check() )
      sp += 0.12 * p()->intellect() * ac->check();
    return sp;
  }

  // Arcane Power (12042, effect 1): +30% danno per la durata del buff.
  double composite_da_multiplier( const action_state_t* s ) const override
  {
    double m = ab::composite_da_multiplier( s );
    if ( p()->buff.arcane_power && p()->buff.arcane_power->up() )
      m *= 1.0 + p()->buff.arcane_power->data().effectN( 1 ).percent();
    return m;
  }

  // Arcane Power (12042, effect 2): +30% costo mana.
  // Clearcasting (12536, effect 1 -1000%): costo 0 per gli incantesimi che l'effetto modifica (WoWSims: il
  // -1000% porta il costo a 0 qualunque altro modificatore ci sia).
  double cost_pct_multiplier() const override
  {
    double m = ab::cost_pct_multiplier();
    if ( p()->buff.arcane_power && p()->buff.arcane_power->up() )
      m *= 1.0 + p()->buff.arcane_power->data().effectN( 2 ).percent();
    if ( clearcasting_applies() )
      return 0.0;
    return m;
  }

  bool clearcasting_applies() const
  {
    auto cc = p()->buff.clearcasting;
    return cc && cc->check() && this->harmful && !this->background && !this->data().powers().empty() &&
           this->data().affected_by( cc->data().effectN( 1 ) );
  }

  // Arcane Missiles pagato da Missile Barrage lascia Clearcasting attivo (WoWSims talents_arcane.go).
  virtual bool keeps_clearcasting() const
  { return false; }

  // Presence of Mind: il prossimo incantesimo con tempo di lancio < 10s diventa istantaneo.
  timespan_t execute_time() const override
  {
    timespan_t t = ab::execute_time();
    if ( !this->channeled && t > 0_ms && t < 10_s && p()->buff.presence_of_mind && p()->buff.presence_of_mind->up() )
      return 0_ms;
    return t;
  }

  // Fire Vulnerability (fuoco, per stack) e Winter's Chill (solo Cono del Gelo, +20%) sul bersaglio.
  double composite_target_multiplier( player_t* t ) const override
  {
    double m = ab::composite_target_multiplier( t );
    if ( !t )
      return m;
    auto td = p()->get_target_data( t );
    if ( dbc::is_school( this->get_school(), SCHOOL_FIRE ) && td->debuff.fire_vulnerability && td->debuff.fire_vulnerability->check() )
      m *= 1.0 + td->debuff.fire_vulnerability->check() * td->debuff.fire_vulnerability->data().effectN( 1 ).percent();
    if ( dbc::is_school( this->get_school(), SCHOOL_FIRE ) )
      m *= p()->fire_power_multiplier( t );
    if ( this->name_str == "cone_of_cold" && td->debuff.winters_chill && td->debuff.winters_chill->check() )
      m *= 1.0 + td->debuff.winters_chill->data().effectN( 1 ).percent();
    return m;
  }

  // Sorcerer's Regalia 4 pezzi (Sudden Insight): ogni lancio di un incantesimo dannoso puo' rendere mana.
  // consume_resource() e' chiamato una volta per lancio (non per i tick in background).
  void consume_resource() override
  {
    // Clearcasting si consuma con il primo incantesimo che rende gratuito.
    bool cc_used = clearcasting_applies() && !keeps_clearcasting();
    ab::consume_resource();
    if ( cc_used )
      p()->buff.clearcasting->expire();
    if ( this->harmful && !this->background )
      p()->proc_sudden_insight();
  }

  mage_t* p()
  { return debug_cast<mage_t*>( this->player ); }

  const mage_t* p() const
  { return debug_cast<const mage_t*>( this->player ); }
};

using mage_spell_t = mage_action_t<spell_t>;

// Ignite DoT (spell 412538: 4s, tick ogni 2s). Il danno totale e' m1% del crit di fuoco
// (m1 = 8/16/24/32/40% per rank di 11119); gestito con residual_action::trigger(),
// che somma il residuo e rinfresca la durata (rolling).
struct ignite_t : public residual_action::residual_periodic_action_t<spell_t>
{
  ignite_t( mage_t* player ) :
    residual_action::residual_periodic_action_t<spell_t>( "ignite", player, player->find_spell( 412538 ) )
  {
  }
};

// ---------------------------------------------------------------------------
// Fireball
// ---------------------------------------------------------------------------
struct fireball_t : public mage_spell_t
{
  fireball_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "fireball", player, player->rank.fireball.find_rank()->spell() )
  {
    parse_options( options_str );
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    spell_t::execute();

    // Hot Streak / Heating Up: crit counters (Pyroblast cast-time stacks)
    p->proc_heating_up( this->execute_state );

    // Master of Elements: refund mana on fire crit
    p->proc_master_of_elements( this->last_resource_cost );

    // Missile Barrage: meta' della chance di Arcane Blast
    if ( this->execute_state->result == RESULT_HIT || this->execute_state->result == RESULT_CRIT )
      p->proc_missile_barrage( false );

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Frostbolt
// ---------------------------------------------------------------------------
struct frostbolt_t : public mage_spell_t
{
  frostbolt_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "frostbolt", player, player->rank.frostbolt.find_rank()->spell() )
  {
    parse_options( options_str );
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    spell_t::execute();

    // Master of Elements: refund mana on frost crit
    p->proc_master_of_elements( this->last_resource_cost );

    // Winter's Chill (11180): chance 20%/rank di stack sul bersaglio colpito (max 5, usati dal Cono del Gelo)
    if ( this->execute_state->result == RESULT_HIT || this->execute_state->result == RESULT_CRIT )
      p->proc_winters_chill( this->target );

    // Missile Barrage: 20%/40% per rank (Frostbolt = meta' di Arcane Blast)
    if ( this->execute_state->result == RESULT_HIT || this->execute_state->result == RESULT_CRIT )
      p->proc_missile_barrage( false );

    // Fingers of Frost: on frost hit, apply buff with 2 charges
    p->trigger_fingers_of_frost();

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Scorch
// ---------------------------------------------------------------------------
struct scorch_t : public mage_spell_t
{
  // maintain_vulnerability=1: la riga dell'APL che tiene Fire Vulnerability; senza, Scorch e' il riempitivo.
  bool maintain_vulnerability = false;

  scorch_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "scorch", player, player->rank.scorch.find_rank()->spell() )
  {
    add_option( opt_bool( "maintain_vulnerability", maintain_vulnerability ) );
    parse_options( options_str );
  }

  // WoWSims (fire APL): Scorch si rilancia per mantenere Fire Vulnerability a 5 stack
  // (o quando la durata residua scende sotto 5s).
  bool ready() override
  {
    auto p = static_cast<mage_t*>( this->player );
    if ( maintain_vulnerability && p->buff.talent_improved_scorch.ok() && this->target )
    {
      auto& fv = p->get_target_data( this->target )->debuff.fire_vulnerability;
      if ( fv && fv->check() >= fv->max_stack() && fv->remains() > 5_s )
        return false;
    }
    return mage_spell_t::ready();
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    spell_t::execute();

    // Improved Scorch (11095): chance di Fire Vulnerability per rank 33/67/100% (valori DBC).
    if ( p->buff.talent_improved_scorch.ok() && this->execute_state->result != RESULT_MISS )
    {
      static constexpr double improved_scorch_chance[] = { 0.33, 0.67, 1.00 };
      auto rank_idx = std::min<size_t>( p->buff.talent_improved_scorch.rank(), 3 ) - 1;
      if ( sim->rng().roll( improved_scorch_chance[ rank_idx ] ) )
        p->get_target_data( this->target )->debuff.fire_vulnerability->trigger();
    }

    // Hot Streak / Heating Up: crit counters
    p->proc_heating_up( this->execute_state );

    // Master of Elements: refund mana on fire crit
    p->proc_master_of_elements( this->last_resource_cost );

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Fire Blast — istantaneo, fire damage, 8s cooldown
// ---------------------------------------------------------------------------
struct fire_blast_t : public mage_spell_t
{
  fire_blast_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "fire_blast", player, player->rank.fire_blast.find_rank()->spell() )
  {
    parse_options( options_str );
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    spell_t::execute();

    // Hot Streak / Heating Up: Fire Blast e' una delle sorgenti di crit contate
    p->proc_heating_up( this->execute_state );

    // Master of Elements: refund mana on fire crit
    p->proc_master_of_elements( this->last_resource_cost );

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Frost Nova — istantaneo, AoE around caster (aoe=-1), frost damage
// ---------------------------------------------------------------------------
struct frost_nova_t : public mage_spell_t
{
  frost_nova_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "frost_nova", player, player->rank.frost_nova.find_rank()->spell() )
  {
    parse_options( options_str );
    aoe = -1;
  }
};

// ---------------------------------------------------------------------------
// Cone of Cold — istantaneo, cone AoE, frost damage
// ---------------------------------------------------------------------------
struct cone_of_cold_t : public mage_spell_t
{
  cone_of_cold_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "cone_of_cold", player, player->rank.cone_of_cold.find_rank()->spell() )
  {
    parse_options( options_str );
    aoe = 5;  // cone-like radius
  }

  // WoWSims (frost APL): Cono del Gelo solo quando Winter's Chill e' a 5 stack sul bersaglio.
  bool ready() override
  {
    auto p = static_cast<mage_t*>( this->player );
    if ( p->buff.talent_winters_chill.ok() && this->target )
    {
      auto& wc = p->get_target_data( this->target )->debuff.winters_chill;
      if ( !wc || wc->check() < wc->max_stack() )
        return false;
    }
    return mage_spell_t::ready();
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    // Winter's Chill (12579, effect 2): +7% spell damage per stack come coefficiente, poi consumato.
    auto td = p->get_target_data( this->target );
    int32_t wc_stacks = td->debuff.winters_chill ? td->debuff.winters_chill->check() : 0;
    double save_coeff = this->spell_power_mod.direct;
    if ( wc_stacks > 0 )
      this->spell_power_mod.direct += wc_stacks * td->debuff.winters_chill->data().effectN( 2 ).percent();

    spell_t::execute();

    this->spell_power_mod.direct = save_coeff;
    if ( td->debuff.winters_chill )
      td->debuff.winters_chill->expire();

    // Master of Elements: refund mana on frost crit
    p->proc_master_of_elements( this->last_resource_cost );

    // Shatter: bonus crit contro bersagli Frozen in mage_action_t::composite_crit_chance().

    // Fingers of Frost: on frost hit, apply buff with 2 charges
    p->trigger_fingers_of_frost();

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Blast Wave — istantaneo, AoE intorno al mago, fire damage
// ---------------------------------------------------------------------------
struct blast_wave_t : public mage_spell_t
{
  blast_wave_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "blast_wave", player, player->rank.blast_wave.find_rank()->spell() )
  {
    parse_options( options_str );
    aoe = -1;
  }
};

// ---------------------------------------------------------------------------
// Arcane Explosion — istantaneo, AoE around caster (aoe=-1), arcane damage
// ---------------------------------------------------------------------------
struct arcane_explosion_t : public mage_spell_t
{
  arcane_explosion_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "arcane_explosion", player, player->rank.arcane_explosion.find_rank()->spell() )
  {
    parse_options( options_str );
    aoe = -1;
  }
};

// ---------------------------------------------------------------------------
// Flamestrike — cast, fire damage, 3.5s cast time, DoT effect
// ---------------------------------------------------------------------------
struct flamestrike_t : public mage_spell_t
{
  flamestrike_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "flamestrike", player, player->rank.flamestrike.find_rank()->spell() )
  {
    parse_options( options_str );
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    spell_t::execute();

    // Master of Elements: refund mana on fire crit
    p->proc_master_of_elements( this->last_resource_cost );

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Blizzard — canalizzato, AoE around caster
// ---------------------------------------------------------------------------
struct blizzard_tick_t : public mage_spell_t
{
  blizzard_tick_t( mage_t* player ) :
    mage_spell_t( "blizzard_tick", player, player->rank.blizzard.find_rank()->debuff() )
  {
    background = dual = true;
    aoe = -1;
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    spell_t::execute();

    // Blizzard tick triggers Fingers of Frost (it's a chill spell)
    if ( p->buff.talent_fingers_of_frost.ok() && this->execute_state->result == RESULT_HIT )
      p->trigger_fingers_of_frost();
  }
};

struct blizzard_t : public mage_spell_t
{
  blizzard_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "blizzard", player, player->rank.blizzard.find_rank()->spell() )
  {
    parse_options( options_str );
    channeled   = true;
    tick_action = new blizzard_tick_t( player );
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    spell_t::execute();

    // Master of Elements: refund mana on frost crit
    p->proc_master_of_elements( this->last_resource_cost );

    // Shatter: bonus crit contro bersagli Frozen in mage_action_t::composite_crit_chance().

    // Fingers of Frost: on frost hit, apply buff with 2 charges
    p->trigger_fingers_of_frost();

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Arcane Missiles — canalizzato, single target
// ---------------------------------------------------------------------------
struct arcane_missiles_tick_t : public mage_spell_t
{
  arcane_missiles_tick_t( mage_t* player ) :
    mage_spell_t( "arcane_missiles_tick", player, player->rank.arcane_missiles.find_rank()->debuff() )
  {
    background = dual = true;
  }
};

struct arcane_missiles_t : public mage_spell_t
{
  arcane_missiles_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "arcane_missiles", player, player->rank.arcane_missiles.find_rank()->spell() )
  {
    parse_options( options_str );
    channeled   = true;
    tick_action = new arcane_missiles_tick_t( player );
  }

  // Missile Barrage (400589): il canale preso con il buff dura -50% (effect 1) e i missili partono ogni
  // 400588 effect 2 / 10 = 0.5s invece di 1s: stessi 5 missili in meta' tempo (come WoWSims). Il canale
  // legge tick e durata dal flag, impostato a ogni lancio prima di spell_t::execute().
  bool barrage_channel = false;

  bool keeps_clearcasting() const override
  { return barrage_channel; }

  double dot_duration_pct_multiplier( const action_state_t* s ) const override
  {
    double m = mage_spell_t::dot_duration_pct_multiplier( s );
    auto p   = static_cast<const mage_t*>( this->player );
    if ( barrage_channel )
      m *= 1.0 + p->buff.missile_barrage->data().effectN( 1 ).percent();
    return m;
  }

  timespan_t tick_time( const action_state_t* s ) const override
  {
    auto p = static_cast<const mage_t*>( this->player );
    if ( barrage_channel && p->buff.talent_missile_barrage.ok() )
      return timespan_t::from_seconds( p->buff.talent_missile_barrage->effectN( 2 ).base_value() / 10.0 );
    return mage_spell_t::tick_time( s );
  }

  double cost_pct_multiplier() const override
  {
    double m = mage_spell_t::cost_pct_multiplier();
    auto p   = static_cast<const mage_t*>( this->player );
    if ( p->buff.missile_barrage && p->buff.missile_barrage->up() )
      m *= 1.0 + p->buff.missile_barrage->data().effectN( 3 ).percent();
    return m;
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );
    bool barrage = p->buff.missile_barrage && p->buff.missile_barrage->up();
    barrage_channel = barrage;

    spell_t::execute();

    // Arcane Concentration: WoWSims tira il talento all'inizio del canale e a ogni missile con 1/6 della
    // chance ciascuno; qui un solo tiro per canale con la chance intera (stesso valore atteso).
    p->proc_clearcasting();

    if ( barrage )
      p->buff.missile_barrage->expire();
  }
};

// ---------------------------------------------------------------------------
// Frostfire Bolt — cast, frostfire damage
// ---------------------------------------------------------------------------
struct frostfire_bolt_t : public mage_spell_t
{
  frostfire_bolt_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "frostfire_bolt", player, player->rank.frostfire_bolt.find_rank()->spell() )
  {
    parse_options( options_str );
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    spell_t::execute();

    // Frostfire Bolt counts for Heating Up / Hot Streak (fire school crit)
    p->proc_heating_up( this->execute_state );

    // Missile Barrage: come Frostbolt, meta' della chance di Arcane Blast (WoWSims: Frostfire Bolt e' tra i trigger)
    if ( this->execute_state->result == RESULT_HIT || this->execute_state->result == RESULT_CRIT )
      p->proc_missile_barrage( false );

    // Master of Elements: refund mana on fire/frost crit
    p->proc_master_of_elements( this->last_resource_cost );

    // Fingers of Frost: Frostfire Bolt is a frost spell
    p->trigger_fingers_of_frost();

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Arcane Blast — istantaneo, arcane damage, 8s cooldown (talent-granted)
// ---------------------------------------------------------------------------
struct arcane_blast_t : public mage_spell_t
{
  arcane_blast_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "arcane_blast", player, player->rank.arcane_blast.find_rank()->spell() )
  {
    parse_options( options_str );
  }

  // Dati DBC 400573: ogni cast di Arcane Blast aggiunge uno stack (max 4, durata 18s).
  // Per stack: +12% dell'Intelletto come danno da incantesimi, +100% costo mana di Arcane Blast.
  // Durante execute() il costo usa gli stack prima di questo cast (cost_stacks_override).
  double cost_stacks_override = -1;

  double raw_stacks() const
  {
    auto p = static_cast<const mage_t*>( this->player );
    return p->buff.arcane_blast_stacks ? p->buff.arcane_blast_stacks->check() : 0;
  }

  double stacks() const
  {
    return cost_stacks_override >= 0 ? cost_stacks_override : raw_stacks();
  }

  double cost() const override
  {
    return mage_spell_t::cost() * ( 1.0 + 1.00 * stacks() );
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    cost_stacks_override = raw_stacks();

    // WoWSims (arcane_blast.go): la carica di questo cast entra PRIMA del suo danno, quindi lo
    // snapshot del danno (dentro spell_t::execute) include lo stack appena guadagnato.
    // Arcane Charges (400573): la durata (18s) parte dal primo stack; gli stack successivi non la rinnovano.
    if ( p->buff.arcane_blast_stacks )
    {
      if ( p->buff.arcane_blast_stacks->up() )
        p->buff.arcane_blast_stacks->increment();
      else
        p->buff.arcane_blast_stacks->trigger();
    }

    spell_t::execute();

    cost_stacks_override = -1;

    // Missile Barrage: 20%/40% per rank su Arcane Blast, solo se il colpo va a segno (come WoWSims)
    if ( this->execute_state && ( this->execute_state->result == RESULT_HIT || this->execute_state->result == RESULT_CRIT ) )
      p->proc_missile_barrage( true );

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Arcane Wrath — cast, arcane damage, 6s cooldown
// ---------------------------------------------------------------------------
struct arcane_wrath_t : public mage_spell_t
{
  arcane_wrath_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "arcane_wrath", player, player->rank.arcane_wrath.find_rank()->spell() )
  {
    parse_options( options_str );
  }

  // 1326082 effect 2: "gains additional Spell Damage equal to 5% of your maximum Mana" (solo questo
  // incantesimo, con il coefficiente dell'effetto di danno; come WoWSims arcane_wrath.go).
  double composite_total_spell_power() const override
  {
    return mage_spell_t::composite_total_spell_power() +
           data().effectN( 2 ).percent() * player->resources.max[ RESOURCE_MANA ];
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    spell_t::execute();

    // Missile Barrage: meta' della chance di Arcane Blast (10% rank 1, 20% rank 2)
    if ( this->execute_state->result == RESULT_HIT || this->execute_state->result == RESULT_CRIT )
      p->proc_missile_barrage( false );

    // Arcane Concentration: "after any damage spell hits a target" (11213), Arcane Wrath compreso
    if ( this->execute_state->result == RESULT_HIT || this->execute_state->result == RESULT_CRIT )
      p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Pyroblast — cast lungo, fire damage, talento 11366
// ---------------------------------------------------------------------------
struct pyroblast_t : public mage_spell_t
{
  pyroblast_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "pyroblast", player, player->rank.pyroblast.find_rank()->spell() )
  {
    parse_options( options_str );
  }

  // WoWSims (fire APL): Pyroblast quando Heating Up e' a 3 stack (o Hot Streak attivo).
  bool ready() override
  {
    auto p = static_cast<mage_t*>( this->player );
    if ( !( p->buff.hot_streak && p->buff.hot_streak->up() ) && p->buff.heating_up->check() < 3 )
      return false;
    return mage_spell_t::ready();
  }

  // Hot Streak: cast istantaneo. Heating Up: -25%/stack del cast time (max 3).
  timespan_t execute_time() const override
  {
    auto p = static_cast<const mage_t*>( this->player );
    if ( p->buff.hot_streak && p->buff.hot_streak->up() )
      return 0_ms;
    return mage_spell_t::execute_time() * p->heating_up_cast_multiplier();
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    // Presence of Mind rende il cast istantaneo: in quel caso Heating Up non si consuma (WoWSims).
    bool pom_instant = p->buff.presence_of_mind && p->buff.presence_of_mind->up();

    // Il cast time (e quindi Heating Up) viene letto da spell_t::execute(): i buff si consumano dopo.
    spell_t::execute();

    if ( p->buff.hot_streak && p->buff.hot_streak->up() )
      p->buff.hot_streak->expire();
    if ( !pom_instant )
      p->buff.heating_up->expire();

    // Master of Elements: refund mana on fire crit
    p->proc_master_of_elements( this->last_resource_cost );

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Combustion — talento 11129, cooldown 180s
// Buff self-only: +10% crit fire su ogni hit, 3 stack, 15s durata.
// E' un self-buff puro: non ha hit, non ha target, non consuma risorse.
// ---------------------------------------------------------------------------
struct combustion_t : public mage_spell_t
{
  combustion_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "combustion", player, player->find_spell( 11129 ) )
  {
    parse_options( options_str );
    // Self-buff: nessun danno, nessun target. Il cooldown (180s) parte quando il buff finisce
    // (Cooldown On Event): non lo avvia spell_t::execute(), lo avvia mage_t::fire_damage_impact().
    harmful = false;
  }

  bool ready() override
  {
    auto p = static_cast<mage_t*>( this->player );
    if ( p->buff.combustion_active )
      return false;
    // WoWSims (fire APL): Combustion quando Fire Vulnerability e' a 5 stack sul bersaglio.
    if ( p->buff.talent_improved_scorch.ok() && this->target )
    {
      auto& fv = p->get_target_data( this->target )->debuff.fire_vulnerability;
      if ( !fv || fv->check() < fv->max_stack() )
        return false;
    }
    return mage_spell_t::ready();
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    // Attiva: durata fino a n crit non periodici di fuoco (n = 3, "Stacks 3 initial" di 11129). L'effect 2 di
    // 11129 lancia subito 28682, quindi il bonus parte da 1 stack prima di ogni colpo (come WoWSims combustion.go).
    p->buff.combustion_active     = true;
    p->buff.combustion_stacks     = 1;
    p->buff.combustion_crits_left = static_cast<int32_t>( this->data().initial_stacks() );
  }
};

// ---------------------------------------------------------------------------
// Ice Lance — istantaneo, frost damage
// ---------------------------------------------------------------------------
struct ice_lance_t : public mage_spell_t
{
  ice_lance_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "ice_lance", player, player->rank.ice_lance.find_rank()->spell() )
  {
    parse_options( options_str );
    // DBC: no SP coefficient stated for Ice Lance (effect 1238151).
    // WoWSims stores SPCoefDirect = 0.115 in overrides (EV-0171).
    // At lv60, SP contribution is minimal (~30 on ~900 DPE) since SP is low.
    spell_power_mod.direct = 0.115;
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    // Ice Lance: x4 damage quando Fingers of Frost è attivo (WoWSims: isFrozen = FoF up)
    double save_multiplier = this->base_dd_multiplier;
    if ( p->is_frozen() )
      this->base_dd_multiplier *= 4.0;  // 100% + 300% bonus

    spell_t::execute();

    // Restore base_dd_multiplier to prevent accumulation across casts
    this->base_dd_multiplier = save_multiplier;

    // Winter's Chill: Ice Lance potenziato (bersaglio Frozen) puo' applicare lo stack
    if ( p->is_frozen() && ( this->execute_state->result == RESULT_HIT || this->execute_state->result == RESULT_CRIT ) )
      p->proc_winters_chill( this->target );

    // Consume Fingers of Frost charge after using it on frozen target
    // is_frozen() = buff.fingers_of_frost->up(), auto-clears when charges hit 0
    if ( p->is_frozen() )
    {
      p->buff.fingers_of_frost->decrement();
    }

    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Evocation — canalizzato, restituisce mana
// ---------------------------------------------------------------------------
// Tick del canale Evocation (ogni 1s, effect 3 di 12051): aura "Modify Power Regen% +1500%" (effect 1).
// La rigenerazione base e' gia' nel motore; l'aura aggiunge percent() * rigenerazione base per tick.
struct evocation_tick_t : public mage_spell_t
{
  evocation_tick_t( mage_t* player ) :
    mage_spell_t( "evocation_tick", player, player->find_spell( 12051 ) )
  {
    background = dual = true;
    harmful = false;
  }

  // Durante il canale: effect 2 (Allow Mana Regen While Casting 100%) rende piena la rigenerazione da Spirito,
  // effect 1 (+1500%) la moltiplica per 16 insieme alla base (come WoWSims evocation.go / mana.go). Il motore
  // aggiunge gia' la rigenerazione normale (ridotta dalla regola dei 5 s): il tick aggiunge la differenza.
  void execute() override
  {
    auto p      = static_cast<mage_t*>( this->player );
    double secs = this->data().effectN( 3 ).period().total_seconds();
    double full = p->resources.base_regen_per_second[ RESOURCE_MANA ] +
                  p->mana_regen_from_spirit() * p->composite_resource_regen_multiplier( RESOURCE_MANA );
    double bonus = ( ( 1.0 + this->data().effectN( 1 ).percent() ) * full - p->resource_regen_per_second( RESOURCE_MANA ) ) * secs;
    p->resource_gain( RESOURCE_MANA, bonus, p->get_gain( "evocation" ) );
  }
};

struct evocation_t : public mage_spell_t
{
  evocation_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "evocation", player, player->rank.evocation.find_rank()->spell() )
  {
    parse_options( options_str );
    channeled = true;
    harmful = false;
    tick_action = new evocation_tick_t( player );
    base_tick_time = this->data().effectN( 3 ).period();
  }
};

// ---------------------------------------------------------------------------
// Arcane Intellect — buff di Intelletta per se stessi / alleati
// ---------------------------------------------------------------------------
struct arcane_intellect_t : public mage_spell_t
{
  arcane_intellect_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "arcane_intellect", player, player->rank.arcane_intellect.find_rank()->spell() )
  {
    parse_options( options_str );
    harmful = false;
    // Buff solo se l'override e' configurato, per evitare double-application
    // con player_t::parse_raid_buffs() che gia' applica l'arcane_intellect raid buff.
    background = sim->overrides.arcane_intellect != 0;
  }
};

// ---------------------------------------------------------------------------
// Mage Armor — autobuff prima del combattimento (grado piu' alto per livello)
// ---------------------------------------------------------------------------
struct mage_armor_t : public mage_spell_t
{
  mage_armor_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "mage_armor", player, player->rank.mage_armor.find_rank()->spell() )
  {
    parse_options( options_str );
    harmful = false;
  }

  bool ready() override
  {
    auto p = static_cast<mage_t*>( this->player );
    if ( !data().ok() || p->buff.mage_armor->check() )
      return false;
    return mage_spell_t::ready();
  }

  void execute() override
  {
    mage_spell_t::execute();
    static_cast<mage_t*>( this->player )->buff.mage_armor->trigger();
  }
};

// ---------------------------------------------------------------------------
// Arcane Brilliance — buff di Intelletto raid
// ---------------------------------------------------------------------------
struct arcane_brilliance_t : public mage_spell_t
{
  arcane_brilliance_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "arcane_brilliance", player, player->rank.arcane_brilliance.find_rank()->spell() )
  {
    parse_options( options_str );
    harmful = false;
  }
};

// ---------------------------------------------------------------------------
// Presence of Mind — cooldown: prossimo incantesimo istantaneo
// Spell 12043: aura "Spell Cast Time -100%", cooldown 180s, Cooldown On Event
// ---------------------------------------------------------------------------
struct presence_of_mind_t : public mage_spell_t
{
  presence_of_mind_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "presence_of_mind", player, player->find_spell( 12043 ) )
  {
    parse_options( options_str );
    harmful = false;
  }

  // WoWSims (presence_of_mind.go, ExtraCastCondition): non si lancia se il buff e' gia' attivo.
  bool ready() override
  {
    auto p = static_cast<mage_t*>( this->player );
    if ( p->buff.presence_of_mind && p->buff.presence_of_mind->up() )
      return false;
    return mage_spell_t::ready();
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    // Cooldown 180s (spell 12043) avviato da spell_t::execute(); il buff (aura infinita, consumata
    // dal prossimo incantesimo con tempo di lancio < 10s) va attivato esplicitamente.
    spell_t::execute();
    p->buff.presence_of_mind->trigger();
  }

  double cost_pct_multiplier() const override
  {
    // Mana cost normale (nessun moltiplicatore)
    return 1.0;
  }
};

// ---------------------------------------------------------------------------
// Arcane Power — cooldown: +30% danno, +30% mana cost per durata buff
// Spell 12042: Duration 15s, Cooldown 180s, +30% damage, +30% mana cost
// ---------------------------------------------------------------------------
struct arcane_power_action_t : public mage_spell_t
{
  arcane_power_action_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "arcane_power", player, player->find_spell( 12042 ) )
  {
    parse_options( options_str );
    harmful = false;
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    // Se il buff è già attivo, non rilanciare
    if ( p->buff.arcane_power && p->buff.arcane_power->up() )
      return;

    // spell_t::execute() avvia il cooldown (180s) dallo spell data; il buff (15s) va attivato esplicitamente
    // perche' lo spell 12042 non ha effetti di danno da cui il buff venga applicato.
    spell_t::execute();
    p->buff.arcane_power->trigger();
  }
};

// ---------------------------------------------------------------------------
// Spell magico — incantesimo con danno e costo gestiti manualmente
// Presence of Mind (12043) usa il vero spell data per il buff.
// Arcane Power (12042) usa il vero spell data per buff+cooldown.
// ---------------------------------------------------------------------------
struct arcane_spell_t : public mage_spell_t
{
  arcane_spell_t( util::string_view name, player_t* player, const spell_data_t* spell ) :
    mage_spell_t( name, player, spell )
  {}

  // Override per gestire moltiplicatore mana cost quando Arcane Power è attivo
  double cost_pct_multiplier() const override
  {
    auto p = static_cast<const mage_t*>( this->player );
    double base = mage_spell_t::cost_pct_multiplier();
    if ( p->buff.arcane_power && p->buff.arcane_power->up() )
      base *= 1.3;  // +30% mana cost
    return base;
  }

  // Override per rendere il cast istantaneo quando Presence of Mind è attivo
  timespan_t execute_time_flat_modifier() const override
  {
    auto p = static_cast<const mage_t*>( this->player );
    if ( p->buff.presence_of_mind && p->buff.presence_of_mind->up() )
      return timespan_t::from_seconds( -999 );
    return 0_ms;
  }
};

struct fireball_ao_t : public arcane_spell_t {
  fireball_ao_t( mage_t* player, util::string_view options_str ) :
    arcane_spell_t( "fireball", player, player->rank.fireball.find_rank()->spell() )
  { parse_options( options_str ); }
  void execute() override {
    auto p = static_cast<mage_t*>( this->player );
    spell_t::execute();
    p->proc_heating_up( this->execute_state );
    p->proc_master_of_elements( this->last_resource_cost );
    p->proc_clearcasting();
  }
};

struct frostbolt_ao_t : public arcane_spell_t {
  frostbolt_ao_t( mage_t* player, util::string_view options_str ) :
    arcane_spell_t( "frostbolt", player, player->rank.frostbolt.find_rank()->spell() )
  { parse_options( options_str ); }
  void execute() override {
    auto p = static_cast<mage_t*>( this->player );
    spell_t::execute();
    p->proc_master_of_elements( this->last_resource_cost );
    // Winter's Chill debuff via DBC callback; frozen_target rimosso → is_frozen()
    p->trigger_fingers_of_frost();
    p->proc_clearcasting();
  }
};

struct scorch_ao_t : public arcane_spell_t {
  scorch_ao_t( mage_t* player, util::string_view options_str ) :
    arcane_spell_t( "scorch", player, player->rank.scorch.find_rank()->spell() )
  { parse_options( options_str ); }
  void execute() override {
    auto p = static_cast<mage_t*>( this->player );
    spell_t::execute();
    p->proc_heating_up( this->execute_state );
    p->proc_master_of_elements( this->last_resource_cost );
    p->proc_clearcasting();
  }
};

// ---------------------------------------------------------------------------
// Cold Snap — talento 12472, resetta i cooldown degli incantesimi Gelo
// ---------------------------------------------------------------------------
struct cold_snap_t : public mage_spell_t
{
  cold_snap_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "cold_snap", player, player->find_spell( 12472 ) )
  {
    parse_options( options_str );
    harmful = false;
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    // Se il cooldown non è pronto, esci
    auto cd = p->get_cooldown( "cold_snap" );
    if ( cd && !cd->up() )
      return;

    // Resetta i cooldown di tutti gli incantesimi Gelo (escluso Cold Snap stesso)
    for ( auto* action : p->action_list )
    {
      auto* spell = debug_cast<spell_t*>( action );
      if ( !spell || !spell->data().ok() )
        continue;
      // Resetta solo se è un incantesimo della scuola Frost
      // e non è Cold Snap stesso
      if ( spell->get_school() == SCHOOL_FROST && spell->data().id() != 12472 )
      {
        auto* spell_cd = p->get_cooldown( spell->name() );
        if ( spell_cd )
          spell_cd->reset( false );
      }
    }

    // spell_t::execute() gestisce il cooldown (600s)
    spell_t::execute();
  }
};

// ---------------------------------------------------------------------------
// Ice Barrier — talento 11426, scudo assorbente sul mago
// Assorbe ${base + SPH * 0.1} danno, dura 15s, cooldown 30s
// ---------------------------------------------------------------------------
namespace {
const spell_data_t* ice_barrier_spell_data( mage_t* player )
{
  int level = player->level();
  if ( level >= 46 )
    return player->find_spell( 13033 );
  if ( level >= 36 )
    return player->find_spell( 13032 );
  if ( level >= 26 )
    return player->find_spell( 13031 );
  return player->find_spell( 11426 );
}
}  // namespace

struct ice_barrier_t : public mage_spell_t
{
  ice_barrier_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "ice_barrier", player, ice_barrier_spell_data( player ) )
  {
    parse_options( options_str );
    harmful = false;
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );

    // Se lo scudo è già attivo, non rilanciare
    if ( p->buff.ice_barrier && p->buff.ice_barrier->up() )
      return;

    // Ice Barrier e' un assorbimento (Absorb Damage, nessun danno): NON chiamare spell_t::execute(),
    // che contava il valore dello scudo come danno DPS (~10% del DPS Gelo). Si avvia solo il cooldown (30s).
    cooldown->start( data().cooldown() );
  }
};

}  // unnamed namespace

// ==========================================================================
// mage_t methods — must be outside the unnamed namespace
// ==========================================================================

// Sorcerer's Regalia (set 1671): i 6 pezzi del profilo (226929/30/31/33/35/36) hanno id_set 1671 in item_data.
void mage_t::init_items()
{
  player_t::init_items();

  sorcerers_regalia_pieces = 0;
  for ( const auto& item : items )
    if ( item.parsed.data.id_set == 1671 )
      sorcerers_regalia_pieces++;
}

void mage_t::init_base_stats()
{
  player_t::init_base_stats();

  // Sorcerer's Regalia, come WoWSims (common/forever/items_sets.go, ItemSetSorcerersRegaliaReissue):
  //  (2) resistenze: nessun effetto sul danno.
  //  (3) 18378 "Increased Mana Regen": 8 mana ogni 5 s (spell_query: Restore Power, base 8).
  //  (6) 14047 "Increase Spell Dam 23": +23 danno e cure da incantesimi (non in sc_spell_data;
  //      valore da WoWSims spells_auto_gen.go, A_MOD_DAMAGE_DONE 23, misc 126 = tutte le scuole magiche).
  if ( sorcerers_regalia_pieces >= 3 )
    resources.base_regen_per_second[ RESOURCE_MANA ] += find_spell( 18378 )->effectN( 1 ).base_value() / 5.0;
  if ( sorcerers_regalia_pieces >= 6 )
    base.stats.spell_power += 23;

  // TODO: verify base spell crit with spell_query for mage class passive
  // Default to warlock value until confirmed
  base.spell_crit_chance = get_passive_player_value( 0.01701, "all_crit" );

  // Rigenerazione durante il lancio: solo dal talento Arcane Meditation (18462, 17/33/50%), letto da
  // parse_all_passive_talents() come gli altri moduli. Il vecchio valore fisso 50 (=100% dopo il min(1,x)
  // del motore) dava al Mago la rigenerazione piena anche lanciando, a differenza di WoWSims.
}

void mage_t::init_spells()
{
  player_t::init_spells();

  // Rileva rotation dal nome del profilo per bypassare talent detection
  // quando class_talents=all attiva tutti i talenti (Fire + Frost contemporaneamente).
  {
    std::string fname = name();
    std::string fname_lower = fname;
    std::transform( fname_lower.begin(), fname_lower.end(), fname_lower.begin(), ::tolower );
    if ( fname_lower.find( "arcano" ) != std::string::npos || fname_lower.find( "arcan" ) != std::string::npos )
      this->rotation = "arcane";
    else if ( fname_lower.find( "fuoco" ) != std::string::npos || fname_lower.find( "fire" ) != std::string::npos )
      this->rotation = "fire";
    else if ( fname_lower.find( "gelo" ) != std::string::npos || fname_lower.find( "frost" ) != std::string::npos )
      this->rotation = "frost";
  }

  // Cattura spec=frost/fire/arcane dal profilo quando "rotation=" non è presente.
  // spec_talents_str contiene il valore RAW di spec= prima della traduzione dbc.
  if ( this->spec.empty() && !this->spec_talents_str.empty() )
  {
    std::string sts = this->spec_talents_str;
    std::string sts_lower = sts;
    std::transform( sts_lower.begin(), sts_lower.end(), sts_lower.begin(), ::tolower );
    if ( sts_lower.find( "fire" ) != std::string::npos )
      this->spec = "fire";
    else if ( sts_lower.find( "frost" ) != std::string::npos )
      this->spec = "frost";
    else if ( sts_lower.find( "arcane" ) != std::string::npos )
      this->spec = "arcane";
  }

  // Fireball: grade 1 (lv1) to grade 12 (lv60) — da RIFERIMENTO-incantesimi-mago.md
  rank.fireball = { this,
    spell_container_t().set_spell(  133 ),  // 1  - rank 1
    spell_container_t().set_spell(  143 ),  // 6  - rank 2
    spell_container_t().set_spell(  145 ),  // 12 - rank 3
    spell_container_t().set_spell( 3140 ),  // 18 - rank 4
    spell_container_t().set_spell( 8400 ),  // 24 - rank 5
    spell_container_t().set_spell( 8401 ),  // 30 - rank 6
    spell_container_t().set_spell( 8402 ),  // 36 - rank 7
    spell_container_t().set_spell(10148 ),  // 42 - rank 8
    spell_container_t().set_spell(10149 ),  // 48 - rank 9
    spell_container_t().set_spell(10150 ),  // 54 - rank 10
    spell_container_t().set_spell(10151 ),  // 60 - rank 11
    spell_container_t().set_spell(25306 ),  // 60 - rank 12
  };

  // Arcane Concentration — talento che dà Clearcasting (10/20/30/40/50% proc, 2%/rank)

  // Frostbolt: grade 0 (lv30) + grade 1 (lv4) to grade 11 (lv60)
  // Il grado 0:13439(30) è il nuovo spell 1.60; i gradi 1+ sono i legacy
  // find_rank() sceglie il grado più alto disponibile al livello del personaggio
  rank.frostbolt = { this,
    spell_container_t().set_spell(   116 ),  // 4  - rank 1
    spell_container_t().set_spell(   205 ),  // 8  - rank 2
    spell_container_t().set_spell(   837 ),  // 14 - rank 3
    spell_container_t().set_spell(  7322 ),  // 20 - rank 4
    spell_container_t().set_spell(  8406 ),  // 26 - rank 5
    spell_container_t().set_spell(  8407 ),  // 32 - rank 6
    spell_container_t().set_spell(  8408 ),  // 38 - rank 7
    spell_container_t().set_spell(10179 ),  // 44 - rank 8
    spell_container_t().set_spell(10180 ),  // 50 - rank 9
    spell_container_t().set_spell(10181 ),  // 56 - rank 10
    spell_container_t().set_spell(25304 ),  // 60 - rank 11
  };

  // Scorch: grade 1 (lv22) to grade 7 (lv58)
  rank.scorch = { this,
    spell_container_t().set_spell( 2948 ),   // 22 - rank 1
    spell_container_t().set_spell( 8444 ),   // 28 - rank 2
    spell_container_t().set_spell( 8445 ),   // 34 - rank 3
    spell_container_t().set_spell( 8446 ),   // 40 - rank 4
    spell_container_t().set_spell(10205 ),   // 46 - rank 5
    spell_container_t().set_spell(10206 ),   // 52 - rank 6
    spell_container_t().set_spell(10207 ),   // 58 - rank 7
  };

  // Fire Blast: grade 1 (lv6) to grade 7 (lv54) — da RIFERIMENTO-incantesimi-mago.md
  rank.fire_blast = { this,
    spell_container_t().set_spell(  2136 ),  // 6  - rank 1
    spell_container_t().set_spell(  2137 ),  // 14 - rank 2
    spell_container_t().set_spell(  2138 ),  // 22 - rank 3
    spell_container_t().set_spell(  8412 ),  // 30 - rank 4
    spell_container_t().set_spell(  8413 ),  // 38 - rank 5
    spell_container_t().set_spell( 10197 ),  // 46 - rank 6
    spell_container_t().set_spell( 10199 ),  // 54 - rank 7
  };

  // Frost Nova: grade 1 (lv10) to grade 4 (lv54)
  rank.frost_nova = { this,
    spell_container_t().set_spell(  122 ),   // 10 - rank 1
    spell_container_t().set_spell(  865 ),   // 26 - rank 2
    spell_container_t().set_spell( 6131 ),   // 40 - rank 3
    spell_container_t().set_spell(10230 ),   // 54 - rank 4
  };

  // Cone of Cold: grade 1 (lv26) to grade 5 (lv58)
  rank.cone_of_cold = { this,
    spell_container_t().set_spell(  120 ),   // 26 - rank 1
    spell_container_t().set_spell( 8492 ),   // 34 - rank 2
    spell_container_t().set_spell(10159 ),   // 42 - rank 3
    spell_container_t().set_spell(10160 ),   // 50 - rank 4
    spell_container_t().set_spell(10161 ),   // 58 - rank 5
  };

  // Blast Wave: grade 1 (lv30) to grade 5 (lv60) — talento
  rank.blast_wave = { this,
    spell_container_t().set_spell( 11113 ),  // 30 - rank 1
    spell_container_t().set_spell( 13018 ),  // 36 - rank 2
    spell_container_t().set_spell( 13019 ),  // 44 - rank 3
    spell_container_t().set_spell( 13020 ),  // 52 - rank 4
    spell_container_t().set_spell( 13021 ),  // 60 - rank 5
  };

  // Arcane Explosion: grade 1 (lv14) to grade 6 (lv54)
  rank.arcane_explosion = { this,
    spell_container_t().set_spell(  1449 ),  // 14 - rank 1
    spell_container_t().set_spell(  8437 ),  // 22 - rank 2
    spell_container_t().set_spell(  8438 ),  // 30 - rank 3
    spell_container_t().set_spell(  8439 ),  // 38 - rank 4
    spell_container_t().set_spell( 10201 ),  // 46 - rank 5
    spell_container_t().set_spell( 10202 ),  // 54 - rank 6
  };

  // Flamestrike: grade 1 (lv16) to grade 6 (lv56)
  // Ogni grado ha DUE id: spell (cast) + debuff (DoT tick)
  rank.flamestrike = { this,
    spell_container_t().set_spell(  2120 ).set_debuff(1279983),  // 16 - rank 1
    spell_container_t().set_spell(  2121 ).set_debuff(1279985),  // 24 - rank 2
    spell_container_t().set_spell(  8422 ).set_debuff(1279987),  // 32 - rank 3
    spell_container_t().set_spell(  8423 ).set_debuff(1279988),  // 40 - rank 4
    spell_container_t().set_spell( 10215 ).set_debuff(1279989),  // 48 - rank 5
    spell_container_t().set_spell( 10216 ).set_debuff(1279990),  // 56 - rank 6
  };

  // Blizzard: grade 1 (lv20) to grade 6 (lv60)
  // Ogni grado ha DUE id: spell (channel) + debuff (tick)
  rank.blizzard = { this,
    spell_container_t().set_spell(    10 ).set_debuff(1279976),  // 20 - rank 1
    spell_container_t().set_spell(  6141 ).set_debuff(1279977),  // 28 - rank 2
    spell_container_t().set_spell(  8427 ).set_debuff(1279978),  // 36 - rank 3
    spell_container_t().set_spell( 10185 ).set_debuff(1279979),  // 44 - rank 4
    spell_container_t().set_spell( 10186 ).set_debuff(1279980),  // 52 - rank 5
    spell_container_t().set_spell( 10187 ).set_debuff(1279949),  // 60 - rank 6
  };

  // Arcane Missiles: grade 1 (lv8) to grade 8 (lv56)
  // Ogni grado ha DUE id: spell (channel) + debuff (tick)
  // grade 1 tick = 7268 (Arcane Missile, il missile singolo)
  rank.arcane_missiles = { this,
    spell_container_t().set_spell(  5143 ).set_debuff( 7268 ),  // 8  - rank 1
    spell_container_t().set_spell(  5144 ).set_debuff( 7269 ),  // 16 - rank 2
    spell_container_t().set_spell(  5145 ).set_debuff( 7270 ),  // 24 - rank 3
    spell_container_t().set_spell(  8416 ).set_debuff( 8419 ),  // 32 - rank 4
    spell_container_t().set_spell(  8417 ).set_debuff( 8418 ),  // 40 - rank 5
    spell_container_t().set_spell( 10211 ).set_debuff(10273 ),  // 48 - rank 6
    spell_container_t().set_spell( 10212 ).set_debuff(10274 ),  // 56 - rank 7
    spell_container_t().set_spell( 25345 ).set_debuff(25346 ),  // 56 - rank 8
  };

  // Frostfire Bolt: grade 1 (lv40) to grade 3 (lv60)
  rank.frostfire_bolt = { this,
    spell_container_t().set_spell( 401502 ),   // 40 - rank 1
    spell_container_t().set_spell(1237312 ),   // 50 - rank 2
    spell_container_t().set_spell(1237313 ),   // 60 - rank 3
  };

  // Arcane Blast: talent-grant (lv20+) — la base (18091, lv35) non ha Class=Mage
  rank.arcane_blast = { this,
    spell_container_t().set_spell( 400574 ),  // 20 - rank 1 (talent)
    spell_container_t().set_spell(1239696 ),  // 30 - rank 2
    spell_container_t().set_spell(1239697 ),  // 40 - rank 3
    spell_container_t().set_spell(1239699 ),  // 50 - rank 4
    spell_container_t().set_spell(1239700 ),  // 60 - rank 5
  };

  // Arcane Wrath: grade 1 (lv25) to grade 4 (lv60) — talento
  rank.arcane_wrath = { this,
    spell_container_t().set_spell(1326079 ),  // 25 - rank 1
    spell_container_t().set_spell(1326080 ),  // 36 - rank 2
    spell_container_t().set_spell(1326081 ),  // 48 - rank 3
    spell_container_t().set_spell(1326082 ),  // 60 - rank 4
  };

  // Pyroblast: grade 1 (lv20) to grade 8 (lv60) — futuro
  rank.pyroblast = { this,
    spell_container_t().set_spell( 11366 ),  // 20 - rank 1
    spell_container_t().set_spell( 12505 ),  // 24 - rank 2
    spell_container_t().set_spell( 12522 ),  // 30 - rank 3
    spell_container_t().set_spell( 12523 ),  // 36 - rank 4
    spell_container_t().set_spell( 12524 ),  // 42 - rank 5
    spell_container_t().set_spell( 12525 ),  // 48 - rank 6
    spell_container_t().set_spell( 12526 ),  // 54 - rank 7
    spell_container_t().set_spell( 18809 ),  // 60 - rank 8
  };

  // Ice Lance: grade 1 (lv20) to grade 6 (lv56) — futuro
  rank.ice_lance = { this,
    spell_container_t().set_spell(1312002 ),  // 20 - rank 1
    spell_container_t().set_spell( 400640 ),  // 28 - rank 2
    spell_container_t().set_spell(1240044 ),  // 34 - rank 3
    spell_container_t().set_spell(1240045 ),  // 42 - rank 4
    spell_container_t().set_spell(1240046 ),  // 48 - rank 5
    spell_container_t().set_spell(1240047 ),  // 56 - rank 6
  };

  // Evocation — canalizzato, restituisce mana (lv20+)
  rank.evocation = { this,
    spell_container_t().set_spell( 12051 ),  // 20 - rank 1 (8s channel, 480s CD)
  };

  // Ignite — DoT da fire crit (spell 412538, trigger 11119 non in DBC)
  rank.ignite = { this,
    spell_container_t().set_spell(412538 ),  // 60 - rank 1 (DoT fire damage on fire crit)
  };

  // Mage Armor: grade 1 (lv34) to grade 3 (lv58)
  rank.mage_armor = { this,
    spell_container_t().set_spell(  6117 ),  // 34 - rank 1
    spell_container_t().set_spell( 22782 ),  // 46 - rank 2
    spell_container_t().set_spell( 22783 ),  // 58 - rank 3
  };

  // Arcane Intellect — buff Intelletto (lv1)
  rank.arcane_intellect = { this,
    spell_container_t().set_spell( 1459 ),  // 1  - rank 1 (3600s duration)
  };

  // Arcane Brilliance — buff Intelletto raid (lv56)
  rank.arcane_brilliance = { this,
    spell_container_t().set_spell( 23028 ),  // 56 - rank 1 (raid, 3600s duration)
  };

  // Rileva talento Arcane Concentation per Clearcasting proc
  buff.talent_arcane_concentration = find_talent_spell( talent_tree::CLASS, 11213 );

  // Rileva talenti Arcano (Passo 4A)
  buff.talent_arcane_power = find_talent_spell( talent_tree::CLASS, 12042 );
  buff.talent_presence_of_mind = find_talent_spell( talent_tree::CLASS, 12043 );
  // Arcane Blast: il trait ha row_req=100 ma il profilo non allocava punti in quella riga.
  // L'APL aggiunge arcane_blast senza controllo .ok() nell'arcane_rotation().

  // Rileva talenti Fuoco
  buff.talent_combustion = find_talent_spell( talent_tree::CLASS, 11129 );
  buff.talent_heating_up = find_talent_spell( talent_tree::CLASS, 400624 );
  buff.talent_pyroblast = find_talent_spell( talent_tree::CLASS, 11366 );
  buff.talent_master_of_elements = find_talent_spell( talent_tree::CLASS, 29074 );
  buff.talent_critical_mass = find_talent_spell( talent_tree::CLASS, 11115 );
  // Ignite talent = spell 11119 (DBC). Il vecchio id 23920 non esiste: Ignite non si attivava mai.
  buff.talent_ignite = find_talent_spell( talent_tree::CLASS, 11119 );
  if ( buff.talent_ignite.ok() )
    buff.ignite_spell_action = new ignite_t( this );

  // Rileva talenti Gelo
  buff.talent_ice_lance = find_talent_spell( talent_tree::CLASS, 1312002 );
  buff.talent_ice_shards = find_talent_spell( talent_tree::CLASS, 11207 );
  buff.talent_cold_snaps = find_talent_spell( talent_tree::CLASS, 12472 );
  buff.talent_ice_barrier = find_talent_spell( talent_tree::CLASS, 11426 );
  buff.talent_fingers_of_frost = find_talent_spell( talent_tree::CLASS, 400647 );
  buff.talent_winters_chill = find_talent_spell( talent_tree::CLASS, 11180 );
  buff.talent_improved_scorch = find_talent_spell( talent_tree::CLASS, 11095 );
  buff.talent_missile_barrage = find_talent_spell( talent_tree::CLASS, 400588 );
  buff.talent_shatter = find_talent_spell( talent_tree::CLASS, 11170 );
  buff.talent_fire_power = find_talent_spell( talent_tree::CLASS, 11124 );

  // Talenti rilevati con successo

  // Arcane Power cooldown: 180s, duration 15s (gestiti da spell 12042)
  // Presence of Mind cooldown: 180s (gestito da spell 12043)

  // Arcane Instability — passive: +3%/6%/9% damage, +3%/6%/9% crit
    // Spell 15058 nel DBC (talento Arcano row=6 col=3, max_rank=3)
  // I valori sono confermati da WoWSims: 3%/rank damage + 3%/rank crit
  // apply via player_talent_t.rank()

  parse_all_class_passives();
  parse_all_passive_talents();
}

void mage_t::init_action_list()
{
  if ( !action_list_str.empty() )
  {
    player_t::init_action_list();
    return;
  }

  clear_action_priority_lists();
  mage_apl::mage( this );
  use_default_action_list = true;
  player_t::init_action_list();
}

void mage_t::create_buffs()
{
  player_t::create_buffs();

  // Mage Armor — armatura di default del Mago in WoWSims (DefaultMageArmor = Mage Armor), 30 min
  buff.mage_armor = make_buff( this, "mage_armor", rank.mage_armor.find_rank()->spell() );

  // Clearcasting buff — spell 12536 (15s, -100% mana cost)
  buff.clearcasting = make_buff( this, "clearcasting", find_spell( 12536 ) );

  // Presence of Mind buff — spell 12043: aura "Spell Cast Time -100%" (infinita)
  // Il cooldown (180s) è gestito dallo spell data
  buff.presence_of_mind = make_buff( this, "presence_of_mind", find_spell( 12043 ) );

  // Arcane Power buff — gestito da spell 12042 (duration 15s, cooldown 180s)
  buff.arcane_power = make_buff( this, "arcane_power", find_spell( 12042 ) );

  // Missile Barrage (400589): prossimo Arcane Missiles piu' corto e gratuito (15s)
  buff.missile_barrage = make_buff( this, "missile_barrage", find_spell( 400589 ) );

  // Combustion buff — spell 11129 (15s, max 3 stacks, +10% crit/fire hit/rank)
  buff.combustion = make_buff( this, "combustion", find_spell( 11129 ) );

  // Heating Up buff — 2 stack, 20s, genera Hot Streak quando Pyroblast lo consuma
  buff.heating_up = make_buff( this, "heating_up", find_spell( 400625 ) );

  // Hot Streak buff — rende Pyroblast istantaneo quando consumato
  buff.hot_streak = make_buff( this, "hot_streak", find_spell( 48108 ) );

  // Fingers of Frost buff — 2 cariche, rende Frostbolt istantaneo quando consumato
  buff.fingers_of_frost = make_buff( this, "fingers_of_frost", find_spell( 400647 ) );

  // Arcane Blast stacking buff — spell 400573 (stackable, max_stacks, 10s duration)
  // Ogni stack: +spell damage pari a % di Intelletto + mana cost aumentato
  // Nessun expire-at-max: i dati dicono "stacks up to 4 times, lasts 18 s".
  // Refresh disabilitato: increment() altrimenti rinnovava i 18s a ogni Arcane Blast (durata media 47s nel
  // report), mentre la durata parte dal primo stack ("lasts 18 s from time of initial application",
  // WoWSims arcane_blast.go: Activate solo se inattiva, poi AddStack).
  buff.arcane_blast_stacks = make_buff(
    this, "arcane_blast_stacks", find_spell( 400573 )
  )->set_max_stack( find_spell( 400573 )->max_stacks() )
   ->set_refresh_behavior( buff_refresh_behavior::DISABLED );
}

void mage_t::init_special_effects()
{
  player_t::init_special_effects();

  using trigger_type = dbc_proc_callback_t::trigger_fn_type;

  // Heating Up / Hot Streak e Master of Elements: nessun driver DBC — sono chiamati
  // direttamente dai cast (proc_heating_up in execute, proc_master_of_elements in execute).
  // Il driver DBC duplicava il conteggio.

  // ---------------------------------------------------------------------------
  // Fingers of Frost — frost hit → apply buff (2 charges, instant frostbolt)
  // ---------------------------------------------------------------------------
  if ( buff.talent_fingers_of_frost.ok() )
  {
    auto* driver = new special_effect_t( this );
    driver->name_str     = buff.talent_fingers_of_frost->name_cstr();
    driver->spell_id     = buff.talent_fingers_of_frost->id();
    driver->proc_chance_ = 1.0;
    special_effects.push_back( driver );

    callbacks.register_callback_trigger_function(
      driver->spell_id, trigger_type::CONDITION,
      []( auto, auto, auto, const action_state_t* s, auto ) {
        return dbc::is_school( s->action->get_school(), SCHOOL_FROST ) && s->result == RESULT_HIT;
      } );

    callbacks.register_callback_execute_function(
      driver->spell_id, [ this ]( auto, auto, auto, auto ) { trigger_fingers_of_frost(); } );

    new dbc_proc_callback_t( this, *driver );
  }

  // ---------------------------------------------------------------------------
  // Winter's Chill — frost hit → set frozen_target = true
  // ---------------------------------------------------------------------------
  if ( buff.talent_winters_chill.ok() )
  {
    auto* driver = new special_effect_t( this );
    driver->name_str     = buff.talent_winters_chill->name_cstr();
    driver->spell_id     = buff.talent_winters_chill->id();
    driver->proc_chance_ = 1.0;
    special_effects.push_back( driver );

    callbacks.register_callback_trigger_function(
      driver->spell_id, trigger_type::CONDITION,
      []( auto, auto, auto, const action_state_t* s, auto ) {
        return dbc::is_school( s->action->get_school(), SCHOOL_FROST ) && s->result == RESULT_HIT;
      } );

    callbacks.register_callback_execute_function(
      driver->spell_id, [ this ]( auto, auto, auto, auto ) {
        // frozen_target replaced by is_frozen() — no longer needed here
      } );

    new dbc_proc_callback_t( this, *driver );
  }

  // ---------------------------------------------------------------------------
  // Improved Scorch — scorch hit → apply Fire Vulnerability debuff
  // ---------------------------------------------------------------------------
  if ( buff.talent_improved_scorch.ok() )
  {
    auto* driver = new special_effect_t( this );
    driver->name_str     = buff.talent_improved_scorch->name_cstr();
    driver->spell_id     = buff.talent_improved_scorch->id();
    driver->proc_chance_ = 1.0;
    special_effects.push_back( driver );

    callbacks.register_callback_trigger_function(
      driver->spell_id, trigger_type::CONDITION,
      []( auto, auto, auto, const action_state_t* s, auto ) {
        return dbc::is_school( s->action->get_school(), SCHOOL_FIRE ) && s->result == RESULT_HIT;
      } );

    callbacks.register_callback_execute_function(
      driver->spell_id,
      [ this ]( auto, auto, player_t* t, auto ) { proc_improved_scorch( t ); } );

    new dbc_proc_callback_t( this, *driver );
  }

  // ---------------------------------------------------------------------------
  // Frostbite root (talent Ice Shock) — frost hit → freeze chance
  // Not modelled: bosses immune to freeze
  // ---------------------------------------------------------------------------
  if ( buff.talent_ice_shock.ok() )
  {
    auto* driver = new special_effect_t( this );
    driver->name_str     = buff.talent_ice_shock->name_cstr();
    driver->spell_id     = buff.talent_ice_shock->id();
    driver->proc_chance_ = 1.0;
    special_effects.push_back( driver );

    callbacks.register_callback_trigger_function(
      driver->spell_id, trigger_type::CONDITION,
      []( auto, auto, auto, const action_state_t* s, auto ) {
        return dbc::is_school( s->action->get_school(), SCHOOL_FROST ) && s->result == RESULT_HIT;
      } );

    callbacks.register_callback_execute_function(
      driver->spell_id, [ this ]( auto, auto, player_t* t, auto ) { proc_frostbite( t ); } );

    new dbc_proc_callback_t( this, *driver );
  }

  // Arcane Concentation proc driver: after any damage spell, 2%/rank chance to trigger Clearcasting.
  // Full talent (5 ranks): 10/20/30/40/50%. Handled by proc_clearcasting() called from
  // fireball_t::execute(), frostbolt_t::execute(), scorch_t::execute().

  // Shatter: +crit vs Frozen targets (handled in execute() of individual spells)
  // Combustion: cooldown activation, +crit, consumed by Pyroblast (handled in combustion_t)

  // TODO: Ingame test needed -- Heating Up driver on Frostfire Bolt (counts for Fire crit?)
}

/* ==========================================================================
 * Target data — debuff sul bersaglio (Fire Vulnerability, Winter's Chill)
 * ==========================================================================
 */
mage_td_t::mage_td_t( player_t& target, mage_t& p ) : actor_target_data_t( &target, &p )
{
  auto make_debuff = [ this, &target ]( bool b, const char* name, const spell_data_t* spell ) {
    return buff_t::make_buff_fallback<buff_t>( target.is_enemy() && b, *this, name, spell );
  };

  // Fire Vulnerability (22959): applicata da Scorch con Improved Scorch (11095)
  debuff.fire_vulnerability = make_debuff( p.buff.talent_improved_scorch.ok(), "fire_vulnerability", p.find_spell( 22959 ) );

  // Winter's Chill (12579): applicato dai colpi di Gelo con Winter's Chill (11180)
  debuff.winters_chill = make_debuff( p.buff.talent_winters_chill.ok(), "winters_chill", p.find_spell( 12579 ) );
}

// Missile Barrage (400588): chance per rank 20/40% su Arcane Blast; Arcane Wrath, Fireball, Frostbolt e
// Frostfire Bolt hanno meta' di quella chance (descrizione del talento e DBC 400588, effect 1).
void mage_t::proc_missile_barrage( bool arcane_blast )
{
  if ( !buff.talent_missile_barrage.ok() )
    return;
  double chance = buff.talent_missile_barrage.rank() == 1 ? 0.20 : 0.40;
  if ( !arcane_blast )
    chance /= 2.0;
  if ( sim->rng().roll( chance ) )
    buff.missile_barrage->trigger();
}

// Winter's Chill (11180): 20%/rank di stack sul bersaglio (max 5, durata 15s, dati DBC 12579).
void mage_t::proc_winters_chill( player_t* target )
{
  if ( !buff.talent_winters_chill.ok() || !target )
    return;
  double chance = 0.20 * buff.talent_winters_chill.rank();
  if ( sim->rng().roll( chance ) )
    get_target_data( target )->debuff.winters_chill->trigger();
}

// Mage Armor, effect 2 (Allow Mana Regen While Casting 50%): si somma ad Arcane Meditation; il motore limita
// il totale al 100% (min(1, x) in resource_regen_per_second, come WoWSims min(SpiritRegenRateCasting, 1)).
double mage_t::composite_mana_regen_while_casting() const
{
  double m = player_t::composite_mana_regen_while_casting();
  if ( buff.mage_armor && buff.mage_armor->check() )
    m += buff.mage_armor->data().effectN( 2 ).percent();
  return m;
}

void mage_t::reset()
{
  player_t::reset();
  for ( auto& charges : mana_gem_charges )
    charges = 1;
}

// Sorcerer's Regalia 4 pezzi, come WoWSims (suddenInsightMana): 450527 "Mana Proc on Cast" ha ProcChance 5
// e fa scattare 450554 "Sudden Insight", Energize 200 mana. Nessuno dei due e' in sc_spell_data: valori da
// WoWSims spells_auto_gen.go.
void mage_t::proc_sudden_insight()
{
  if ( sorcerers_regalia_pieces < 4 )
    return;
  if ( rng().roll( 0.05 ) )
    resource_gain( RESOURCE_MANA, 200.0, get_gain( "sudden_insight" ) );
}

/*
 * Clearcasting proc: se il talento Arcane Concentation è preso,
 * la probabilità di trigger è 2% per punto talento (ranks 1-5: 10/20/30/40/50%).
 * Il buff dura 15s e riduce del 100% il costo mana del prossimo incantesimo.
 *
 * Verificato con spell_query=11213: Effect#1 values=(2,4,6,8,10) → 2%/rank.
 * Nota: la descrizione in-game dice "$m1% chance" dove m1 viene dal valore dell'effetto.
 * Il valore 2%/rank è confermato; la descrizione in-game $/10;s1% del buff 12536
 * indica -100% mana cost (valore -1000 / 10 = -100%).
 */
void mage_t::proc_clearcasting()
{
  if ( !buff.talent_arcane_concentration.ok() )
    return;

  double proc_chance = 0.02 * buff.talent_arcane_concentration.rank();
  if ( proc_chance <= 0.0 )
    return;

  if ( sim->rng().roll( proc_chance ) )
    buff.clearcasting->trigger();
}

/* ==========================================================================
 * Heating Up / Hot Streak — proc handler
 * ==========================================================================
 * Quando un fire spell critta, incrementa consecutive_fire_crits.
 * A 2 stack: applica Hot Streak (48108) e resetta il contatore.
 */
void mage_t::proc_heating_up( const action_state_t* s )
{
  // Heating Up (400625, DBC): ogni crit non periodico di Fireball / Frostfire Bolt / Fire Blast / Scorch
  // aggiunge uno stack (max 3, durata 20s). Ogni stack riduce del 25% il cast time della prossima Pyroblast.
  // Fire Blast aggiunge uno stack in piu' ad ogni danno (anche senza crit), come WoWSims.
  // Hot Streak (48108) non e' nel modello WoWSims del Fuoco: nessun proc qui.
  if ( !s || !buff.talent_heating_up.ok() )
    return;

  bool fire_blast = s->action && s->action->name_str == "fire_blast";
  bool landed     = s->result == RESULT_HIT || s->result == RESULT_CRIT;

  if ( s->result == RESULT_CRIT )
    buff.heating_up->trigger();
  if ( fire_blast && landed )
    buff.heating_up->trigger();
}

/* ==========================================================================
 * Master of Elements — refund mana su fire/frost crit
 * ==========================================================================
 * Rank 1: 10%, Rank 2: 20%, Rank 3: 30% del mana base dello spell
 * Il caller passa mana_base (il costo base del cast corrente).
 */
void mage_t::proc_master_of_elements( double mana_base )
{
  if ( !buff.talent_master_of_elements.ok() )
    return;

  double refund_pct = 0.1 * buff.talent_master_of_elements.rank();
  if ( refund_pct <= 0.0 || mana_base <= 0.0 )
    return;

  resource_gain( RESOURCE_MANA, mana_base * refund_pct );
}

/* ==========================================================================
 * Frozen status — match WoWSims isFrozen()
 * ==========================================================================
 * Il bersaglio è "Frozen" SOLO quando l'aura Fingers of Frost è attiva.
 */
bool mage_t::is_frozen() const
{
  return buff.fingers_of_frost && buff.fingers_of_frost->up();
}

/* ==========================================================================
 * Fingers of Frost — trigger sul frost hit
 * ==========================================================================
 * Su ogni frost spell hit, 100% chance di applicare FoF con 2 cariche.
 */
void mage_t::trigger_fingers_of_frost()
{
  if ( !buff.talent_fingers_of_frost.ok() )
    return;

  // Se il buff non è pieno, applica
  if ( buff.fingers_of_frost && (!buff.fingers_of_frost->up()
      || buff.fingers_of_frost->check() < buff.fingers_of_frost->data().max_stacks()) )
  {
    buff.fingers_of_frost->trigger();
    // is_frozen() checks buff.fingers_of_frost->up() — no manual flag needed
  }
}

/* ==========================================================================
 * Winter's Chill / Frostbite — applica debuff di congelamento
 * ==========================================================================
 * Frostbolt, Cone of Cold, Blizzard applicano Winter's Chill (20% dmg taken
 * per stack, +7% SP per stack). Si accumula fino a 5 stack.
 * Frostbite (15%/rank) aggiunge una chance di freeze, ma non modellato.
 */
void mage_t::proc_frostbite( player_t* target )
{
  // Winter's Chill: debuff applicato dal DBC callback (frozen_target rimosso)
  // Frozen status è ora determinato da is_frozen() = Fingers of Frost up (WoWSims match)

  // Frostbite: 15%/rank chance di Freeze (non modellato per i boss)
  if ( buff.talent_ice_shock.ok() )
  {
    double freeze_chance = 0.15 * buff.talent_ice_shock.rank();
    // Non modellato: i boss sono immuni al freeze
  }
}

/* ==========================================================================
 * Improved Scorch — Fire Vulnerability debuff
 * ==========================================================================
 * Quando Scorch colpisce, applica Fire Vulnerability (+3%/rank Fire dmg taken)
 */
int32_t& mage_t::improved_scorch_stacks()
{
  // Per single-target, il debuff è sempre su un solo target
  // In futuro: usare EnemyAuraArray
  static int32_t stacks = 0;
  return stacks;
}

/* ==========================================================================
 * Shatter — +crit vs Frozen targets
 * ==========================================================================
 * Rank 1: 17%, Rank 2: 33%, Rank 3: 50%
 */
double mage_t::shatter_crit_value() const
{
  if ( !buff.talent_shatter.ok() )
    return 0.0;
  // Valori: 17/33/50 per rank 1/2/3
  switch ( buff.talent_shatter.rank() )
  {
    case 1: return 0.17;
    case 2: return 0.33;
    case 3: return 0.50;
    default: return 0.0;
  }
}

/* ==========================================================================
 * Frostbite — probabilità di Freeze (15%/rank)
 * ==========================================================================
 * Non modellato: i boss sono immuni al freeze
 */
double mage_t::frostbite_freeze_chance() const
{
  if ( !buff.talent_ice_shock.ok() )
    return 0.0;
  return 0.15 * buff.talent_ice_shock.rank();
}

/* ==========================================================================
 * Improved Scorch — Fire Vulnerability debuff (on hit)
 * ==========================================================================
 */
void mage_t::proc_improved_scorch( player_t* target )
{
  // In single-target, il debuff è gestito localmente
  // Il danno bonus è applicato dai dati passivi (ParseStatic)
  // Il debuff visualizzato è gestito dal DBC
}

/* ==========================================================================
 * ignite_spell_t — spell wrapper per applicare il DoT Ignite manualmente
 *
 * Il DoT viene creato dal motore DBC tramite il flow standard execute()
 * → schedule_travel() → impact() → trigger_dot().
 * Per istantaneo, time_to_travel == 0 → impact() è chiamato subito.
 *
 * Il danno del DoT deve corrispondere al fire damage del crit che lo
 * ha attivato. Override di calculate_crit_damage_bonus() per restituire
 * il valore memorizzato invece di ricalcolare il bonus critico.
 * ==========================================================================
 */

/* ==========================================================================
 * apply_ignite — applica il DoT Ignite su un target quando un fire spell critta
 * ==========================================================================
 */
void mage_t::apply_ignite( player_t* target, double crit_amount )
{
  if ( !buff.talent_ignite.ok() || !buff.ignite_spell_action || crit_amount <= 0.0 )
    return;

  // m1 = 8% per rank (talent 11119 rank 1..5 → 8..40%)
  double pct = 0.08 * buff.talent_ignite.rank();
  residual_action::trigger( buff.ignite_spell_action, target, crit_amount * pct );
}

/* ==========================================================================
 * Hook a impact() dei danni di fuoco (diretti): Ignite su crit, stack di Combustion.
 * ==========================================================================
 */
void mage_t::fire_damage_impact( action_t* a, action_state_t* s )
{
  if ( !dbc::is_school( a->get_school(), SCHOOL_FIRE ) )
    return;
  if ( s->result != RESULT_HIT && s->result != RESULT_CRIT )
    return;

  // Combustion: ogni hit di fuoco aggiunge uno stack (+10% crit, max 10); ogni crit consuma
  // una carica. Finito il conteggio di crit, il buff finisce e parte il cooldown (180s).
  if ( buff.combustion_active )
  {
    if ( buff.combustion_stacks < 10 )
      ++buff.combustion_stacks;

    if ( s->result == RESULT_CRIT && --buff.combustion_crits_left <= 0 )
    {
      buff.combustion_active = false;
      buff.combustion_stacks = 0;
      get_cooldown( "combustion" )->start( find_spell( 11129 )->cooldown() );
    }
  }

  // Ignite: crit di fuoco
  if ( s->result == RESULT_CRIT )
    apply_ignite( s->target, s->result_amount );
}

double mage_t::combustion_crit_bonus() const
{
  if ( !buff.combustion_active )
    return 0.0;
  return 0.10 * buff.combustion_stacks;
}

// Fire Power (11124, effect 1 = 1/2/3 per rank, entrambi gli effetti Dummy): +1/2/3% al danno di fuoco per
// ogni effetto di fuoco sul bersaglio, massimo 4 (descrizione: "up to ${$s1*4}%"). Come WoWSims (talents_fire.go,
// registerFirePower): contano Fire Vulnerability (Improved Scorch), Ignite e le DoT di Fireball e Pyroblast;
// Impact non e' modellato. Ignite (residual, non mage_action_t) non riceve il bonus, come in WoWSims.
double mage_t::fire_power_multiplier( player_t* target ) const
{
  if ( !buff.talent_fire_power.ok() || !target )
    return 1.0;

  int count = 0;
  auto td   = target_data[ target ];
  if ( td && td->debuff.fire_vulnerability && td->debuff.fire_vulnerability->check() )
    count++;
  for ( const char* n : { "ignite", "fireball", "pyroblast" } )
  {
    dot_t* d = target->find_dot( n, const_cast<mage_t*>( this ) );
    if ( d && d->is_ticking() )
      count++;
  }

  return 1.0 + 0.01 * buff.talent_fire_power.rank() * std::min( count, 4 );
}

double mage_t::heating_up_cast_multiplier() const
{
  if ( !buff.talent_heating_up.ok() )
    return 1.0;
  return 1.0 - 0.25 * buff.heating_up->check();
}

namespace {

// ---------------------------------------------------------------------------
// Mana gems — Conjure Mana Ruby/Citrine/Jade/Agate (10054, 10053, 3552, 759). Come WoWSims: una carica
// per gemma a inizio combattimento (conjured prima del pull). Ripristino da Replenish Mana
// (10058 / 10057 / 10052 / 5405, effect 1). Cooldown condiviso 120s (categoria dell'oggetto).
// Usata solo se il mana ci sta: mana + ripristino <= max. Si usa per prima la gemma superiore.
// ---------------------------------------------------------------------------
struct mana_gem_t : public mage_spell_t
{
  static constexpr unsigned gem_replenish[] = { 10058, 10057, 10052, 5405 };  // Ruby, Citrine, Jade, Agate

  mana_gem_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "mana_gem", player, player->find_spell( 10058 ) )
  {
    parse_options( options_str );
    harmful     = false;
    trigger_gcd = 0_ms;
  }

  int gem_index() const
  {
    auto p = static_cast<const mage_t*>( this->player );
    for ( size_t i = 0; i < mage_t::NUM_MANA_GEMS; i++ )
      if ( p->mana_gem_charges[ i ] > 0 )
        return static_cast<int>( i );
    return -1;
  }

  double gem_mana( int i ) const
  {
    return this->player->find_spell( gem_replenish[ i ] )->effectN( 1 ).average( this->player );
  }

  bool ready() override
  {
    int i = gem_index();
    if ( i < 0 )
      return false;
    if ( this->player->resources.current[ RESOURCE_MANA ] + gem_mana( i ) > this->player->resources.max[ RESOURCE_MANA ] )
      return false;
    return mage_spell_t::ready();
  }

  void execute() override
  {
    auto p = static_cast<mage_t*>( this->player );
    int i  = gem_index();
    if ( i < 0 )
      return;
    p->mana_gem_charges[ i ]--;
    p->resource_gain( RESOURCE_MANA, gem_mana( i ), p->get_gain( "mana_gem" ) );
    this->cooldown->start( 120_s );
  }
};

// ---------------------------------------------------------------------------
// Robe of the Archmage (14152): on-use 18385 Replenish Mana, Energize 500 mana con delta 0.5 (250-750).
// Azione del modulo al posto di use_item: l'effetto generico dell'oggetto in questo SimC rende il mana due
// volte (500 + 500, visto nel log) e usa i 60s di categoria dello spell invece dei 5 min dell'oggetto
// (WoWSims db.json: onUse cooldownMs 300000). Fuori dal GCD, come un oggetto.
// ---------------------------------------------------------------------------
struct robe_of_the_archmage_t : public mage_spell_t
{
  robe_of_the_archmage_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "robe_of_the_archmage", player, player->find_spell( 18385 ) )
  {
    parse_options( options_str );
    harmful     = false;
    trigger_gcd = 0_ms;
    cooldown->duration = 300_s;
  }

  bool ready() override
  {
    if ( this->player->items[ SLOT_CHEST ].parsed.data.id != 14152 )
      return false;
    return mage_spell_t::ready();
  }

  void execute() override
  {
    const auto& e = data().effectN( 1 );
    double mana   = rng().range( e.min( this->player ), e.max( this->player ) );
    this->player->resource_gain( RESOURCE_MANA, mana, this->player->get_gain( "robe_of_the_archmage" ) );
    cooldown->start();
  }
};

// ---------------------------------------------------------------------------
// Wand (Shoot, spell 5019): attacco a distanza automatico con l'arma nello slot ranged.
// Lo sparo perso mentre si lancia o si canalizza (il wand non spara durante un cast).
// ---------------------------------------------------------------------------
struct wand_shoot_attack_t : public ranged_attack_t
{
  wand_shoot_attack_t( mage_t* player ) :
    ranged_attack_t( "shoot", player, player->find_spell( 5019 ) )
  {
    weapon            = &player->equipped_weapons[ SLOT_RANGED ];
    weapon_multiplier = 1.0;
    base_execute_time = weapon->swing_time;
    school            = SCHOOL_PHYSICAL;
    trigger_gcd       = 0_ms;
    background        = true;
    repeating         = true;
    may_crit          = true;
  }

  result_e calculate_result( action_state_t* s ) const override
  {
    auto p = static_cast<const mage_t*>( this->player );
    if ( p->executing || p->channeling )
      return RESULT_MISS;
    return ranged_attack_t::calculate_result( s );
  }
};

struct shoot_t : public mage_spell_t
{
  shoot_t( mage_t* player, util::string_view options_str ) :
    mage_spell_t( "shoot", player, player->find_spell( 5019 ) )
  {
    parse_options( options_str );
    harmful               = false;
    trigger_gcd           = 0_ms;
    ignore_false_positive = true;
    player->ranged_attack = new wand_shoot_attack_t( player );
  }

  bool ready() override
  {
    return this->player->ranged_attack->execute_event == nullptr;
  }

  void execute() override
  {
    this->player->ranged_attack->schedule_execute();
  }
};

}  // namespace

action_t* mage_t::create_action( util::string_view name, util::string_view options_str )
{
  if ( name == "mana_gem" )
    return new mana_gem_t( this, options_str );
  if ( name == "robe_of_the_archmage" )
    return new robe_of_the_archmage_t( this, options_str );
  if ( name == "shoot" )
  {
    if ( equipped_weapons[ SLOT_RANGED ].type == WEAPON_NONE )
      return nullptr;
    return new shoot_t( this, options_str );
  }

  if ( name == "fireball" )
    return new fireball_t( this, options_str );
  if ( name == "frostbolt" )
    return new frostbolt_t( this, options_str );
  if ( name == "scorch" )
    return new scorch_t( this, options_str );

  if ( name == "fire_blast" )
    return new fire_blast_t( this, options_str );
  if ( name == "frost_nova" )
    return new frost_nova_t( this, options_str );
  if ( name == "cone_of_cold" )
    return new cone_of_cold_t( this, options_str );
  if ( name == "blast_wave" )
    return new blast_wave_t( this, options_str );
  if ( name == "arcane_explosion" )
    return new arcane_explosion_t( this, options_str );
  if ( name == "flamestrike" )
    return new flamestrike_t( this, options_str );
  if ( name == "blizzard" )
    return new blizzard_t( this, options_str );
  if ( name == "arcane_missiles" )
    return new arcane_missiles_t( this, options_str );
  if ( name == "frostfire_bolt" )
    return new frostfire_bolt_t( this, options_str );
  if ( name == "arcane_blast" )
    return new arcane_blast_t( this, options_str );
  if ( name == "arcane_wrath" )
    return new arcane_wrath_t( this, options_str );
  if ( name == "pyroblast" )
    return new pyroblast_t( this, options_str );
  // Ice Lance — talento 1312002
  if ( name == "ice_lance" )
  {
    if ( buff.talent_ice_lance.ok() )
      return new ice_lance_t( this, options_str );
    return nullptr;
  }

  if ( name == "evocation" )
    return new evocation_t( this, options_str );
  if ( name == "arcane_intellect" )
    return new arcane_intellect_t( this, options_str );
  if ( name == "arcane_brilliance" )
    return new arcane_brilliance_t( this, options_str );
  if ( name == "mage_armor" )
    return new mage_armor_t( this, options_str );

  // Presence of Mind — spell 12043, -100% cast time sul prossimo spell (cooldown 180s)
  if ( name == "presence_of_mind" )
    return new presence_of_mind_t( this, options_str );
  // Arcane Power — spell 12042, +30% dmg, +30% mana cost, 15s durata, cooldown 180s
  if ( name == "arcane_power" )
    return new arcane_power_action_t( this, options_str );

  // Combustion — talento 11129, cooldown 180s
  if ( name == "combustion" )
    return new combustion_t( this, options_str );

  // Cold Snap — talento 12472, resetta i cooldown Gelo
  if ( name == "cold_snap" )
  {
    if ( buff.talent_cold_snaps.ok() )
      return new cold_snap_t( this, options_str );
    return nullptr;
  }

  // Ice Barrier — talento 11426, scudo assorbente
  if ( name == "ice_barrier" )
  {
    if ( buff.talent_ice_barrier.ok() )
      return new ice_barrier_t( this, options_str );
    return nullptr;
  }

  return player_t::create_action( name, options_str );
}

const module_t* module_t::mage()
{
  static mage_module_t m;
  return &m;
}
