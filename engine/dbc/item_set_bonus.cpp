#include "item_set_bonus.hpp"

#include "config.hpp"

#include "client_data.hpp"
#include "generated/item_set_bonus.inc"
#if SC_USE_PTR == 1
#include "generated/item_set_bonus_ptr.inc"
#endif

#include <array>

bool item_set_bonus_t::has_spec( int spec_id ) const
{
  // Check dbc-driven specs
  if ( spec > 0 )
  {
    return spec_id == spec;
  }

  // Check all specs
  if ( spec == -1 )
  {
    return true;
  }

  // Give up
  return false;
}

bool item_set_bonus_t::has_spec( specialization_e s ) const
{
  return has_spec( static_cast<int>( s ) );
}

bool item_set_bonus_t::has_item( unsigned item_id ) const
{
  for ( unsigned int i : item_ids )
  {
    if ( i == item_id )
      return true;

    if ( i == 0 )
      break;
  }
  return false;
}

util::span<const item_set_bonus_t> item_set_bonus_t::data( bool ptr )
{
  return SC_DBC_GET_DATA( __set_bonus_data, __ptr_set_bonus_data, ptr );
}
