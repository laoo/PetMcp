#include <catch2/catch_test_macros.hpp>

#include "machine/Ieee488Bus.hpp"
#include "pet/machine/Machine.hpp"
#include "pet/machine/Programs.hpp"
#include "sd2pet/Sd2Pet.hpp"
#include "support/DiskImage.hpp"
#include "support/Files.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The fast talk of PetDrive as an option of the SD2PET
// (docs/hardware/sd2pet.md): the drive on a bus of its own, with a PET's end
// moved line by line as the kernal and a program's loop move it; then on the
// PET, through PIA2's pulse mode. The last needs VICE's ROMs, and skips
// without them.

using pet::machine::Clock;
using pet::machine::IEEE_ATN;
using pet::machine::IEEE_DAV;
using pet::machine::IEEE_EOI;
using pet::machine::IEEE_NDAC;
using pet::machine::IEEE_NRFD;

namespace
{

using Bytes = std::vector<std::uint8_t>;

constexpr std::size_t BLOCK = 256;
constexpr std::uint8_t LISTEN = 0x28;
constexpr std::uint8_t UNLISTEN = 0x3f;
constexpr std::uint8_t TALK = 0x48;
constexpr std::uint8_t UNTALK = 0x5f;
constexpr std::uint8_t SECONDARY = 0x60;
constexpr std::uint8_t SECONDARY_FAST = 0x70;
constexpr std::uint8_t OPEN = 0xf0;
constexpr std::uint8_t CLOSE = 0xe0;

/// Where a sector of a D64 is in its file.
std::size_t offsetOf( unsigned track, unsigned sector )
{
  std::size_t sectors = sector;
  for ( unsigned at = 1; at < track; ++at )
  {
    if ( at < 18 )
    {
      sectors += 21;
    }
    else if ( at < 25 )
    {
      sectors += 19;
    }
    else
    {
      sectors += at < 31 ? 18 : 17;
    }
  }
  return sectors * BLOCK;
}

/// Bytes no two of which look alike at a shift.
Bytes pattern( std::size_t size, unsigned seed )
{
  Bytes bytes( size );
  unsigned state = seed;
  for ( std::uint8_t& byte : bytes )
  {
    state = ( state * 1103515245U ) + 12345U;
    byte = static_cast<std::uint8_t>( state >> 16U );
  }
  return bytes;
}

/// A disk with a file of a length of its own kind each, and every sector of
/// tracks 1, 2 and 35 filled.
Bytes disk()
{
  Bytes image = pet::test::makeD64( "FAST",
                                    "FT",
                                    { { .name = "LONG", .bytes = pattern( 700, 1 ) },
                                      { .name = "EVEN", .bytes = pattern( 512, 2 ) },
                                      { .name = "SECTORS", .bytes = pattern( 508, 3 ) } } );
  Bytes const filling = pattern( image.size(), 4 );
  for ( auto const& [from, to] :
        { std::pair{ offsetOf( 1, 0 ), offsetOf( 3, 0 ) }, std::pair{ offsetOf( 35, 0 ), image.size() } } )
  {
    std::copy( filling.begin() + static_cast<std::ptrdiff_t>( from ),
               filling.begin() + static_cast<std::ptrdiff_t>( to ),
               image.begin() + static_cast<std::ptrdiff_t>( from ) );
  }
  return image;
}

Bytes sectorOf( Bytes const& image, unsigned track, unsigned sector )
{
  auto const from = image.begin() + static_cast<std::ptrdiff_t>( offsetOf( track, sector ) );
  return { from, from + BLOCK };
}

struct Taken
{
  Bytes data;
  bool eoi{};
};

/// The PET's end of a bus with the drive on it.
class PetEnd
{
public:
  explicit PetEnd( bool fast )
  {
    pet::test::writeFile( mDirectory.path() / "fast.d64", mImage );
    drive.setFastTalk( fast );
    REQUIRE( drive.mount( mDirectory.path() / "fast.d64" ) == "00, OK,00,00" );
  }

  [[nodiscard]] Bytes const& image() const
  {
    return mImage;
  }

  [[nodiscard]] std::filesystem::path directory() const
  {
    return mDirectory.path();
  }

  void open( std::uint8_t channel, std::string_view name )
  {
    commands( { LISTEN, static_cast<std::uint8_t>( OPEN | channel ) } );
    send( name );
    commands( { UNLISTEN } );
  }

  void close( std::uint8_t channel )
  {
    commands( { LISTEN, static_cast<std::uint8_t>( CLOSE | channel ), UNLISTEN } );
  }

  /// PRINT#15.
  std::string command( std::string_view text )
  {
    commands( { LISTEN, SECONDARY | 15U } );
    send( text );
    commands( { UNLISTEN } );
    return drive.status();
  }

  /// CHKIN: TALK, which leaves NRFD and NDAC low.
  void talk( std::uint8_t channel, bool fast )
  {
    commands( { TALK, static_cast<std::uint8_t>( ( fast ? SECONDARY_FAST : SECONDARY ) | channel ) }, true );
    // STA $E821 with the pulse mode lets go of NDAC.
    pull( IEEE_NDAC, !fast );
    idle( 10 );
  }

  /// CLRCHN: NRFD goes high, then ATN low.
  void untalk()
  {
    pull( IEEE_NRFD, false );
    pull( IEEE_NDAC, false );
    idle( 10 );
    CHECK_FALSE( bus.low( IEEE_DAV ) );
    commands( { UNTALK } );
  }

  /// NRFD high and low again without ATN, NDAC low meanwhile as a STA $E821
  /// with $34 pulls it: the talk ends and begins anew.
  void breakOff()
  {
    pull( IEEE_NRFD, false );
    idle( 10 );
    CHECK_FALSE( bus.low( IEEE_DAV ) );
    CHECK_FALSE( bus.low( IEEE_EOI ) );
    pull( IEEE_NDAC, true );
    idle( 10 );
    CHECK_FALSE( bus.low( IEEE_DAV ) );
    pull( IEEE_NRFD, true );
    idle( 4 );
    pull( IEEE_NDAC, false );
    idle( 10 );
  }

  /// Whether a block comes at all.
  bool offered()
  {
    return wait( [&] { return bus.low( IEEE_DAV ); }, 20'000 );
  }

  /// `count` bytes of the next block, one each `interval` cycles.
  Taken take( std::size_t count = BLOCK, unsigned interval = 8 )
  {
    REQUIRE( offered() );
    Taken taken{ .data = {}, .eoi = bus.low( IEEE_EOI ) };
    for ( std::size_t at = 0; at < count; ++at )
    {
      CHECK( bus.low( IEEE_DAV ) );
      taken.data.push_back( bus.data() );
      pull( IEEE_NDAC, true );
      idle( 1 );
      pull( IEEE_NDAC, false );
      idle( interval - 1 );
    }
    return taken;
  }

  /// The ordinary handshake, up to EOI.
  Bytes receive()
  {
    Bytes bytes;
    for ( bool last = false; !last; )
    {
      pull( IEEE_NRFD, false );
      REQUIRE( wait( [&] { return bus.low( IEEE_DAV ); }, 20'000 ) );
      bytes.push_back( static_cast<std::uint8_t>( ~bus.data() ) );
      last = bus.low( IEEE_EOI );
      pull( IEEE_NRFD, true );
      idle( 4 );
      pull( IEEE_NDAC, false );
      REQUIRE( wait( [&] { return !bus.low( IEEE_DAV ); }, 20'000 ) );
      pull( IEEE_NDAC, true );
    }
    return bytes;
  }

  pet::machine::Ieee488Bus bus;
  pet::sd2pet::Sd2Pet drive{ bus };

private:
  void pull( std::uint8_t line, bool low )
  {
    bus.setPetLine( line, low, mNow );
  }

  void idle( unsigned cycles )
  {
    for ( unsigned i = 0; i < cycles; ++i )
    {
      drive.cycle( mNow++ );
    }
  }

  template <class Condition>
  bool wait( Condition const& condition, unsigned cycles )
  {
    for ( unsigned i = 0; i < cycles && !condition(); ++i )
    {
      idle( 1 );
    }
    return condition();
  }

  void byte( std::uint8_t value, bool eoi )
  {
    REQUIRE( wait( [&] { return !bus.low( IEEE_NRFD ) && bus.low( IEEE_NDAC ); }, 20'000 ) );
    bus.setPetData( static_cast<std::uint8_t>( ~value ), mNow );
    pull( IEEE_EOI, eoi );
    pull( IEEE_DAV, true );
    REQUIRE( wait( [&] { return !bus.low( IEEE_NDAC ); }, 20'000 ) );
    pull( IEEE_DAV, false );
    pull( IEEE_EOI, false );
    bus.setPetData( 0xff, mNow );
    idle( 4 );
  }

  void commands( std::initializer_list<std::uint8_t> bytes, bool toListen = false )
  {
    pull( IEEE_ATN, true );
    idle( 20 );
    for ( std::uint8_t const value : bytes )
    {
      byte( value, false );
    }
    pull( IEEE_NRFD, toListen );
    pull( IEEE_NDAC, toListen );
    pull( IEEE_ATN, false );
    idle( 20 );
  }

  void send( std::string_view text )
  {
    for ( std::size_t at = 0; at < text.size(); ++at )
    {
      byte( static_cast<std::uint8_t>( text[at] ), at + 1 == text.size() );
    }
  }

  pet::test::TemporaryDirectory mDirectory;
  Bytes mImage{ disk() };
  Clock mNow{ 1 };
};

/// A file's bytes as its blocks hold them.
Bytes filledUp( Bytes bytes )
{
  bytes.resize( ( ( bytes.size() + BLOCK - 1 ) / BLOCK ) * BLOCK );
  return bytes;
}

} // namespace

TEST_CASE( "without the option the SD2PET does not know the fast talk", "[drive][fast]" )
{
  PetEnd pet{ false };
  CHECK( pet.command( "XF" ).starts_with( "30," ) );
  pet.open( 5, "#" );
  CHECK( pet.command( "U1:5 0 1 0" ) == "00, OK,00,00" );
  pet.talk( 5, true );
  CHECK_FALSE( pet.offered() );
  pet.untalk();
}

TEST_CASE( "XF says that the drive knows the fast talk", "[drive][fast]" )
{
  PetEnd pet{ true };
  CHECK( pet.command( "XF" ) == "00, OK,00,00" );
  CHECK( pet.command( "XF1" ).starts_with( "30," ) );
}

TEST_CASE( "a # channel sends its buffer, then the sectors behind it across the tracks", "[drive][fast]" )
{
  PetEnd pet{ true };
  pet.open( 5, "#" );
  CHECK( pet.command( "U1:5 0 1 19" ) == "00, OK,00,00" );
  pet.talk( 5, true );
  for ( auto const& [track, sector] : { std::pair{ 1U, 19U }, { 1U, 20U }, { 2U, 0U }, { 2U, 1U } } )
  {
    INFO( track << ',' << sector );
    auto const block = pet.take();
    CHECK( block.data == sectorOf( pet.image(), track, sector ) );
    CHECK_FALSE( block.eoi );
  }
  pet.untalk();

  // The next talk goes on; the ordinary one still sends the buffer.
  pet.talk( 5, true );
  auto const next = pet.take();
  CHECK( next.data == sectorOf( pet.image(), 2, 2 ) );
  pet.untalk();
  pet.talk( 5, false );
  CHECK( pet.receive() == sectorOf( pet.image(), 1, 19 ) );
  pet.untalk();
  CHECK( pet.drive.status() == "00, OK,00,00" );
}

TEST_CASE( "a block is right with one LDA $E820 behind the other", "[drive][fast]" )
{
  PetEnd pet{ true };
  pet.open( 5, "#" );
  pet.command( "U1:5 0 1 0" );
  pet.talk( 5, true );
  auto const block = pet.take( BLOCK, 4 );
  CHECK( block.data == sectorOf( pet.image(), 1, 0 ) );
  pet.untalk();
}

TEST_CASE( "EOI is low during the disk's last sector, and nothing follows it", "[drive][fast]" )
{
  PetEnd pet{ true };
  pet.open( 5, "#" );
  pet.command( "U1:5 0 35 15" );
  pet.talk( 5, true );
  auto const before = pet.take();
  CHECK_FALSE( before.eoi );
  auto const last = pet.take();
  CHECK( last.data == sectorOf( pet.image(), 35, 16 ) );
  CHECK( last.eoi );
  CHECK_FALSE( pet.offered() );
  pet.untalk();

  // Another U1 starts it anew.
  pet.command( "U1:5 0 1 0" );
  pet.talk( 5, true );
  auto const again = pet.take();
  CHECK( again.data == sectorOf( pet.image(), 1, 0 ) );
  pet.untalk();
}

TEST_CASE( "a block not taken whole comes again", "[drive][fast]" )
{
  PetEnd pet{ true };
  pet.open( 5, "#" );
  pet.command( "U1:5 0 1 0" );
  for ( std::size_t const taken : { std::size_t{ 100 }, std::size_t{ 255 } } )
  {
    pet.talk( 5, true );
    pet.take( taken );
    pet.untalk();
  }
  pet.talk( 5, true );
  auto const buffer = pet.take();
  CHECK( buffer.data == sectorOf( pet.image(), 1, 0 ) );
  pet.take( 1 );
  pet.untalk();
  pet.talk( 5, true );
  auto const second = pet.take();
  CHECK( second.data == sectorOf( pet.image(), 1, 1 ) );
  pet.untalk();
}

TEST_CASE( "NRFD high and low again sends the block from its start, without another TALK", "[drive][fast]" )
{
  PetEnd pet{ true };
  pet.open( 5, "#" );
  pet.command( "U1:5 0 35 15" );
  pet.talk( 5, true );
  for ( std::size_t const taken : { std::size_t{ 0 }, std::size_t{ 100 }, std::size_t{ 255 } } )
  {
    INFO( taken );
    pet.take( taken );
    pet.breakOff();
  }
  auto const buffer = pet.take();
  CHECK( buffer.data == sectorOf( pet.image(), 35, 15 ) );

  // Behind a block taken whole the next one comes, and the last keeps EOI.
  pet.breakOff();
  pet.take( 40 );
  pet.breakOff();
  auto const last = pet.take();
  CHECK( last.data == sectorOf( pet.image(), 35, 16 ) );
  CHECK( last.eoi );
  pet.breakOff();
  CHECK_FALSE( pet.offered() );
  pet.untalk();
  CHECK( pet.drive.status() == "00, OK,00,00" );
}

TEST_CASE( "a file goes in blocks, the last filled up with zeros and under EOI", "[drive][fast]" )
{
  PetEnd pet{ true };
  for ( auto const& [name, bytes] : { std::pair{ "LONG", pattern( 700, 1 ) },
                                      std::pair{ "EVEN", pattern( 512, 2 ) },
                                      std::pair{ "SECTORS", pattern( 508, 3 ) } } )
  {
    INFO( name );
    pet.open( 2, name );
    pet.talk( 2, true );
    Bytes read;
    std::size_t blocks = 0;
    for ( bool last = false; !last; ++blocks )
    {
      REQUIRE( blocks < 4 );
      auto const block = pet.take();
      read.insert( read.end(), block.data.begin(), block.data.end() );
      last = block.eoi;
    }
    CHECK( read == filledUp( bytes ) );
    CHECK_FALSE( pet.offered() );
    pet.untalk();
    pet.close( 2 );
  }
}

TEST_CASE( "a file's block cut short is not lost to the ordinary talk", "[drive][fast]" )
{
  PetEnd pet{ true };
  Bytes const bytes = pattern( 700, 1 );
  pet.open( 2, "LONG" );
  pet.talk( 2, true );
  pet.take();
  // The second block ends in the file's third sector, the buffer's by then.
  pet.take( 200 );
  pet.untalk();
  pet.talk( 2, false );
  CHECK( pet.receive() == Bytes( bytes.begin() + BLOCK, bytes.end() ) );
  pet.untalk();
}

TEST_CASE( "a file on the card talks fast as one in an image does", "[drive][fast]" )
{
  PetEnd pet{ true };
  Bytes const bytes = pattern( 600, 5 );
  pet::test::writeFile( pet.directory() / "HOST.PRG", bytes );
  pet.drive.setCard( pet.directory() );
  pet.open( 2, "HOST.PRG" );
  pet.talk( 2, true );
  auto const first = pet.take();
  CHECK( std::equal( first.data.begin(), first.data.end(), bytes.begin() ) );
  pet.take( 10 );
  pet.untalk();
  pet.talk( 2, false );
  CHECK( pet.receive() == Bytes( bytes.begin() + BLOCK, bytes.end() ) );
  pet.untalk();
}

TEST_CASE( "a channel that cannot talk fast sends nothing", "[drive][fast]" )
{
  PetEnd pet{ true };
  // A listing and the error channel answer 70; a closed channel nothing.
  pet.open( 0, "$" );
  pet.talk( 0, true );
  CHECK_FALSE( pet.offered() );
  pet.untalk();
  CHECK( pet.drive.status().starts_with( "70," ) );

  pet.command( "I" );
  pet.talk( 15, true );
  CHECK_FALSE( pet.offered() );
  pet.untalk();
  CHECK( pet.drive.status().starts_with( "70," ) );

  pet.command( "I" );
  pet.talk( 9, true );
  CHECK_FALSE( pet.offered() );
  pet.untalk();
  CHECK( pet.drive.status() == "00, OK,00,00" );
}

TEST_CASE( "on the PET a loop of LDA $E820 reads the disk at 14 cycles a byte", "[roms][drive][fast]" )
{
  auto roms = pet::machine::Roms::load( PET_TEST_ROM_DIR );
  if ( !roms )
  {
    SKIP( "no ROMs in " << PET_TEST_ROM_DIR );
  }
  pet::test::TemporaryDirectory const directory;
  Bytes const image = disk();
  pet::test::writeFile( directory.path() / "fast.d64", image );
  pet::machine::Machine machine{ std::move( *roms ) };
  machine.setDriveFastTalk( true );
  REQUIRE( machine.mountDisk( directory.path() / "fast.d64" ) == "00, OK,00,00" );
  machine.runFrames( 100 );
  auto const type = [&]( std::string_view text )
  { pet::machine::typeKeys( machine, pet::machine::petsciiTyped( text ), 600 ); };
  type( "open15,8,15:open5,8,21,\"#\"\r" );
  type( "print#15,\"u1:5 0 1 20\"\r" );
  machine.runFrames( 60 );

  // The loop of PetDrive's README, for two blocks to $2000, with the
  // interrupts off so that its cycles can be counted.
  constexpr std::array<std::uint8_t, 45> loop{
    0xa2, 0x05,       // 1000 LDX #5
    0x20, 0xc6, 0xff, // 1002 JSR CHKIN
    0x78,             // 1005 SEI
    0xa9, 0x2c,       // 1006 LDA #$2C
    0x8d, 0x21, 0xe8, // 1008 STA $E821
    0xa2, 0x02,       // 100B LDX #2
    0xa0, 0x00,       // 100D LDY #0
    0x2c, 0x40, 0xe8, // 100F BIT $E840
    0x30, 0xfb,       // 1012 BMI $100F
    0xad, 0x20, 0xe8, // 1014 LDA $E820
    0x99, 0x00, 0x20, // 1017 STA $2000,Y
    0xc8,             // 101A INY
    0xd0, 0xf7,       // 101B BNE $1014
    0xee, 0x19, 0x10, // 101D INC $1019
    0xca,             // 1020 DEX
    0xd0, 0xec,       // 1021 BNE $100F
    0x58,             // 1023 CLI
    0x20, 0xcc, 0xff, // 1024 JSR CLRCHN
    0xa9, 0x01,       // 1027 LDA #1
    0x8d, 0x00, 0x30, // 1029 STA $3000
    0x60,             // 102C RTS
  };
  for ( std::size_t at = 0; at < loop.size(); ++at )
  {
    machine.poke( static_cast<std::uint16_t>( 0x1000 + at ), loop.at( at ) );
  }
  machine.poke( 0x3000, 0 );
  type( "sys4096\r" );
  auto const run =
      machine.runUntil( []( pet::machine::Machine const& pet ) { return pet.peek( 0x3000 ) == 1; }, 2'000'000 );
  REQUIRE( run.reason == pet::machine::StopReason::CONDITION );
  Bytes read( 2 * BLOCK );
  for ( std::size_t at = 0; at < read.size(); ++at )
  {
    read[at] = machine.peek( static_cast<std::uint16_t>( 0x2000 + at ) );
  }
  Bytes wanted = sectorOf( image, 1, 20 );
  Bytes const second = sectorOf( image, 2, 0 );
  wanted.insert( wanted.end(), second.begin(), second.end() );
  CHECK( read == wanted );

  // Between the first and the last fall of NDAC within the second block.
  std::vector<Clock> falls;
  bool wasLow = false;
  for ( std::size_t index = machine.ieeeTraceLength(); index-- > 0; )
  {
    auto const event = machine.ieeeTraced( index );
    bool const low = ( event.petLines & IEEE_NDAC ) != 0;
    if ( low && !wasLow && ( event.petLines & IEEE_ATN ) == 0 )
    {
      falls.push_back( event.cycle );
    }
    wasLow = low;
  }
  REQUIRE( falls.size() > BLOCK );
  std::size_t loops = 0;
  for ( std::size_t at = 1; at < falls.size(); ++at )
  {
    loops += falls[at] - falls[at - 1] == 14 ? 1 : 0;
  }
  CHECK( loops == 2 * ( BLOCK - 1 ) );
}
