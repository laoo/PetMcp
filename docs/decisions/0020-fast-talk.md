# 0020: The SD2PET speaks PetDrive's fast talk when asked to

**Status:** accepted

## Context

The owner builds an IEEE-488 drive of their own, PetDrive (`../PetDrive`), which sends blocks of 256
bytes to a program that acknowledges each byte by reading it, in the pulse mode of the PET's 6520:
14 cycles a byte or fewer, where the SD2PET's handshake takes 58 at best. Programs that use it need
a drive that speaks it to run in the emulator.

The emulated drive is an SD2PET running NODISKEMU ([0010](0010-sd2pet.md)), which does not. A
second drive, PetDrive itself with its own DOS, would be a second DOS to port and to keep in step
with, for one feature of the bus.

## Decision

- The fast talk is an option of the emulated SD2PET, **off unless asked for**: `--fast-talk`, or
  `disk.fast_talk`. Off, the drive is NODISKEMU's alone.
- On, it follows PetDrive in what a program sees: the secondary address plus 16, the blocks, EOI,
  a block sent again when it was not taken whole, `XF`, and the channels refused.
- Everything else stays NODISKEMU's: its DOS, its channels, its ordinary talk and its timing.
- The blocks are made in a file of their own, `FastTalk.cpp`. The files ported from NODISKEMU only
  call it.

## Consequences

- A program that works with the option on has not been shown to work with the owner's SD2PET, only
  with PetDrive.
- PetDrive decides. A change of its protocol is to be followed here.
