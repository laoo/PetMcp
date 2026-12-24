#pragma once

// The fast talk of the owner's PetDrive (../PetDrive/README.md, "Fast
// reading"), as an option of the emulated SD2PET: what its blocks hold, as the
// DOS_FAST parts of ../TangPet/fw/dos/dos.c have it. How they go over the bus
// is Sd2Pet's. NODISKEMU has nothing of it: docs/decisions/0020-fast-talk.md.

#include "sd2pet/DosTypes.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace pet::sd2pet
{

struct Dos;

inline constexpr std::size_t FAST_BLOCK_SIZE = 256;

struct FastTalkState
{
  /// What a # channel sends after its buffer.
  struct Follow
  {
    /// The sector that comes next; track 0 when there is none.
    std::uint8_t track;
    std::uint8_t sector;
    /// Whether the buffer itself has gone.
    bool sent;
  };

  /// Whether the drive knows the fast talk at all.
  bool enabled{};
  std::array<Follow, 16> follow{};
};

struct FastBlock
{
  std::array<std::uint8_t, FAST_BLOCK_SIZE> data{};
  /// The last one: it goes with EOI.
  bool last{};
};

/// A channel before a block was taken from it, to send a block again that the
/// PET did not take whole.
struct FastMark
{
  /// Where the channel's buffer is; null when nothing is marked.
  Buffer* at{};
  Buffer buffer{};
  std::array<std::uint8_t, FAST_BLOCK_SIZE> data{};
  FastTalkState::Follow follow{};
};

/// A # buffer was opened on `channel`: nothing follows it until a sector is
/// read into it.
void fastBufferOpened( Dos& dos, std::uint8_t channel );
/// U1 or B-R read a sector into `channel`'s buffer: those behind it follow.
void fastSectorRead( Dos& dos, std::uint8_t channel, std::uint8_t part, std::uint8_t track, std::uint8_t sector );

/// Whether a buffer's channel can talk fast: a file being read, or a # buffer
/// of one sector.
[[nodiscard]] bool canTalkFast( Buffer const& buf );

/// Takes the next block from `channel`, noting in `mark` how the channel was.
/// False when there is none.
[[nodiscard]] bool fastFill( Dos& dos, std::uint8_t channel, FastBlock& block, FastMark& mark );
/// Puts `channel` back to where `mark` has it, unless it was closed since.
void fastRestore( Dos& dos, std::uint8_t channel, FastMark& mark );

} // namespace pet::sd2pet
