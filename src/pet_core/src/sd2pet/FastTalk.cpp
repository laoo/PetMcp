#include "sd2pet/FastTalk.hpp"

#include "sd2pet/Dos.hpp"

#include <algorithm>
#include <span>
#include <utility>

namespace pet::sd2pet
{

namespace
{

/// The buffer, then the sectors behind the one read into it, in the disk's
/// order, up to its end.
bool fillFromSectors( Dos& dos, Buffer const& buf, FastTalkState::Follow& follow, FastBlock& block )
{
  if ( !follow.sent )
  {
    std::ranges::copy( std::span{ buf.data, FAST_BLOCK_SIZE }, block.data.begin() );
    follow.sent = true;
  }
  else
  {
    if ( follow.track == 0 )
    {
      return false;
    }
    // Beside the channel's own buffer, which an ordinary TALK still sends.
    Buffer sector{};
    sector.data = block.data.data();
    std::uint8_t const part = buf.pvt.buffer.part;
    // The error channel keeps what it says unless this read fails.
    std::uint8_t const error = std::exchange( dos.errors.currentError, ERROR_OK );
    readSector( dos, &sector, part, follow.track, follow.sector );
    if ( dos.errors.currentError != ERROR_OK )
    {
      follow.track = 0;
      return false;
    }
    dos.errors.currentError = error;
    d64NextSector( dos, part, follow.track, follow.sector );
  }
  block.last = follow.track == 0;
  return true;
}

/// The file's bytes, the last block filled up with zeros. The next sector is
/// read as soon as the last byte of one is taken, as the ordinary talk does,
/// so that the last block is known for it.
bool fillFromFile( Dos& dos, Buffer& buf, FastBlock& block )
{
  std::size_t filled = 0;
  bool open = buf.read;
  while ( open && filled < FAST_BLOCK_SIZE )
  {
    if ( buf.position <= buf.lastused )
    {
      block.data.at( filled++ ) = buf.data[buf.position];
      if ( buf.position++ < buf.lastused )
      {
        continue;
      }
    }
    if ( buf.sendeoi )
    {
      buf.read = false;
      open = false;
    }
    else
    {
      // A refill that fails has set the error and closed the channel.
      open = buf.refill( dos, &buf ) == 0;
    }
  }
  std::fill( block.data.begin() + static_cast<std::ptrdiff_t>( filled ), block.data.end(), std::uint8_t{ 0 } );
  block.last = !open;
  return filled != 0;
}

} // namespace

void fastBufferOpened( Dos& dos, std::uint8_t channel )
{
  if ( channel < dos.fastTalk.follow.size() )
  {
    dos.fastTalk.follow.at( channel ) = {};
  }
}

void fastSectorRead( Dos& dos, std::uint8_t channel, std::uint8_t part, std::uint8_t track, std::uint8_t sector )
{
  if ( channel < dos.fastTalk.follow.size() )
  {
    d64NextSector( dos, part, track, sector );
    dos.fastTalk.follow.at( channel ) = { .track = track, .sector = sector, .sent = false };
  }
}

bool canTalkFast( Buffer const& buf )
{
  if ( buf.refill == directbufferRefill )
  {
    return buf.pvt.buffer.size == 1;
  }
  return !buf.write && buf.recordlen == 0 && ( isD64FileRead( buf ) || isFatFileRead( buf ) );
}

bool fastFill( Dos& dos, std::uint8_t channel, FastBlock& block, FastMark& mark )
{
  mark.at = nullptr;
  Buffer* const buf = findBuffer( dos, channel );
  if ( buf == nullptr || !canTalkFast( *buf ) )
  {
    return false;
  }
  auto& follow = dos.fastTalk.follow.at( channel );
  mark.buffer = *buf;
  std::ranges::copy( std::span{ buf->data, FAST_BLOCK_SIZE }, mark.data.begin() );
  mark.follow = follow;
  bool const filled = buf->refill == directbufferRefill ? fillFromSectors( dos, *buf, follow, block )
                                                        : fillFromFile( dos, *buf, block );
  mark.at = filled ? buf : nullptr;
  return filled;
}

void fastRestore( Dos& dos, std::uint8_t channel, FastMark& mark )
{
  if ( mark.at != nullptr && findBuffer( dos, channel ) == mark.at )
  {
    *mark.at = mark.buffer;
    std::ranges::copy( mark.data, mark.at->data );
    dos.fastTalk.follow.at( channel ) = mark.follow;
  }
  mark.at = nullptr;
}

} // namespace pet::sd2pet
