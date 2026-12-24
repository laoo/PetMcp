#include <catch2/catch_test_macros.hpp>

#include "machine/Pia6520.hpp"
#include "pet/machine/Machine.hpp"
#include "pet/machine/Programs.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

// CA2 and CB2 of the 6520 as outputs: by hand, in the handshake mode and in
// the pulse mode, where one access is one cycle low; first the chip alone,
// then on the PET, where CA2 of PIA2 is IEEE-488's NDAC and a run of
// LDA $E820 pulses it once a byte. The second part needs VICE's ROMs; skips
// without them.

using pet::machine::Clock;
using pet::machine::Machine;
using pet::machine::Pia6520;

namespace
{

constexpr std::uint16_t PORT_A = 0;
constexpr std::uint16_t CONTROL_A = 1;
constexpr std::uint16_t PORT_B = 2;
constexpr std::uint16_t CONTROL_B = 3;

constexpr std::uint8_t MANUAL_LOW = 0x34;
constexpr std::uint8_t MANUAL_HIGH = 0x3c;
constexpr std::uint8_t HANDSHAKE = 0x24;
constexpr std::uint8_t PULSE = 0x2c;
constexpr std::uint8_t PULSE_DIRECTION = 0x28;

class Pins final : public pet::machine::PiaPorts
{
public:
  bool ca2{ true };
  bool cb2{ true };

  std::uint8_t readPa() override
  {
    return 0x5a;
  }

  std::uint8_t readPb() override
  {
    return 0xff;
  }

  void storePa( std::uint8_t /*byte*/ ) override {}

  void storePb( std::uint8_t /*byte*/ ) override {}

  void setCa2( bool state ) override
  {
    ca2 = state;
  }

  void setCb2( bool state ) override
  {
    cb2 = state;
  }
};

/// A PIA stepped as the PET steps it, which counts the cycles a device that
/// looks after each cycle's access finds CA2 and CB2 low in.
struct Bench
{
  Pins pins;
  Pia6520 pia{ pins };
  Clock now{};
  unsigned ca2Low{};
  unsigned cb2Low{};

  Bench()
  {
    pia.reset( 0 );
  }

  std::uint8_t read( std::uint16_t address )
  {
    pia.beginCycle();
    std::uint8_t const value = pia.read( address, now );
    endCycle();
    return value;
  }

  void write( std::uint16_t address, std::uint8_t value )
  {
    pia.beginCycle();
    pia.store( address, value, now );
    endCycle();
  }

  void idle( unsigned cycles )
  {
    for ( unsigned i = 0; i < cycles; ++i )
    {
      pia.beginCycle();
      endCycle();
    }
  }

private:
  void endCycle()
  {
    ca2Low += pins.ca2 ? 0 : 1;
    cb2Low += pins.cb2 ? 0 : 1;
    ++now;
  }
};

std::unique_ptr<Machine> booted()
{
  auto roms = pet::machine::Roms::load( PET_TEST_ROM_DIR );
  if ( !roms )
  {
    return nullptr;
  }
  auto machine = std::make_unique<Machine>( std::move( *roms ) );
  machine->runFrames( 100 );
  return machine;
}

constexpr unsigned READS = 8;
constexpr Clock LDA_ABSOLUTE = 4;

/// At $1000, run by SYS: pulse mode, READS times LDA $E820 in a row, then
/// NDAC high by hand.
void startReads( Machine& machine )
{
  std::uint16_t at = 0x1000;
  auto const put = [&]( auto const& bytes )
  {
    for ( std::uint8_t const byte : bytes )
    {
      machine.poke( at++, byte );
    }
  };
  put( std::array<std::uint8_t, 6>{ 0x78, 0xa9, PULSE, 0x8d, 0x21, 0xe8 } );
  for ( unsigned i = 0; i < READS; ++i )
  {
    put( std::array<std::uint8_t, 3>{ 0xad, 0x20, 0xe8 } );
  }
  put( std::array<std::uint8_t, 7>{ 0xa9, MANUAL_HIGH, 0x8d, 0x21, 0xe8, 0x58, 0x60 } );
  pet::machine::queueKeys( machine, "SYS4096\r" );
}

} // namespace

TEST_CASE( "CA2 and CB2 set by hand stay where they are put, whatever is read or written", "[pia]" )
{
  Bench bench;
  bench.write( CONTROL_A, MANUAL_LOW );
  bench.write( CONTROL_B, MANUAL_LOW );
  bench.idle( 3 );
  CHECK_FALSE( bench.pins.ca2 );
  CHECK_FALSE( bench.pins.cb2 );

  bench.write( CONTROL_A, MANUAL_HIGH );
  bench.write( CONTROL_B, MANUAL_HIGH );
  bench.ca2Low = 0;
  bench.cb2Low = 0;
  static_cast<void>( bench.read( PORT_A ) );
  bench.write( PORT_B, 0x55 );
  bench.idle( 3 );
  CHECK( bench.ca2Low == 0 );
  CHECK( bench.cb2Low == 0 );
}

TEST_CASE( "in pulse mode each read of port A has CA2 low for one cycle", "[pia]" )
{
  Bench bench;
  bench.write( CONTROL_A, PULSE );
  bench.idle( 3 );
  CHECK( bench.ca2Low == 0 );

  CHECK( bench.read( PORT_A ) == 0x5a );
  CHECK_FALSE( bench.pins.ca2 );
  CHECK_FALSE( bench.pia.snapshot().ca2 );
  bench.idle( 1 );
  CHECK( bench.pins.ca2 );
  CHECK( bench.pia.snapshot().ca2 );
  bench.idle( 3 );
  CHECK( bench.ca2Low == 1 );

  // Nothing else makes one: the other registers, a write to port A, CA1, a
  // peek, and a read of the direction register.
  bench.ca2Low = 0;
  static_cast<void>( bench.read( CONTROL_A ) );
  static_cast<void>( bench.read( PORT_B ) );
  bench.write( PORT_A, 0 );
  bench.pia.signal( Pia6520::Line::CA1, false, bench.now );
  bench.pia.signal( Pia6520::Line::CA1, true, bench.now );
  static_cast<void>( bench.pia.peek( PORT_A ) );
  bench.write( CONTROL_A, PULSE_DIRECTION );
  static_cast<void>( bench.read( PORT_A ) );
  bench.idle( 3 );
  CHECK( bench.ca2Low == 0 );
}

TEST_CASE( "in pulse mode each write to port B has CB2 low for one cycle", "[pia]" )
{
  Bench bench;
  bench.write( CONTROL_B, PULSE );
  bench.write( PORT_B, 0x55 );
  CHECK_FALSE( bench.pins.cb2 );
  bench.idle( 3 );
  CHECK( bench.pins.cb2 );
  CHECK( bench.cb2Low == 1 );

  static_cast<void>( bench.read( PORT_B ) );
  bench.idle( 3 );
  CHECK( bench.cb2Low == 1 );
}

TEST_CASE( "in handshake mode CA2 stays low from a read of port A until CA1's active edge", "[pia]" )
{
  Bench bench;
  bench.write( CONTROL_A, HANDSHAKE );
  static_cast<void>( bench.read( PORT_A ) );
  bench.idle( 5 );
  CHECK_FALSE( bench.pins.ca2 );
  bench.pia.signal( Pia6520::Line::CA1, false, bench.now );
  CHECK( bench.pins.ca2 );
}

TEST_CASE( "on the PET, LDA $E820 in pulse mode pulses NDAC once a byte", "[roms][pia]" )
{
  auto machine = booted();
  if ( !machine )
  {
    SKIP( "no ROMs in " << PET_TEST_ROM_DIR );
  }
  std::size_t const before = machine->ieeeTraceLength();
  startReads( *machine );
  machine->runFrames( 10 );

  // NDAC falls and rises, and nothing else on the bus moves.
  std::size_t const changes = machine->ieeeTraceLength() - before;
  REQUIRE( changes == std::size_t{ READS } * 2 );
  Clock fell = 0;
  for ( unsigned i = 0; i < READS; ++i )
  {
    auto const fall = machine->ieeeTraced( changes - 1 - ( std::size_t{ i } * 2 ) );
    auto const rise = machine->ieeeTraced( changes - 2 - ( std::size_t{ i } * 2 ) );
    INFO( "read " << i );
    CHECK( ( fall.petLines & pet::machine::IEEE_NDAC ) != 0 );
    CHECK( ( rise.petLines & pet::machine::IEEE_NDAC ) == 0 );
    CHECK( rise.cycle == fall.cycle + 1 );
    if ( i > 0 )
    {
      CHECK( fall.cycle == fell + LDA_ABSOLUTE );
    }
    fell = fall.cycle;
  }
}
