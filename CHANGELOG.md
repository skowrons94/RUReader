# Changes

## v1.2

Time stamps: each roll-over is now counted once.

- V1725/V1730 PHA with extended time stamp and roll-over events (0x1n80 bit
  26): times jumped by 2^47 ticks (6.5 days on a V1725) at every roll-over.
  These runs have to be converted again. Energies and times between nearby hits
  were right.
- Boards without extended time stamp (V1724): an event after a long silence
  could be placed one roll-over (10.7 s) too early.
- WebDAQ coincidence files (.wdqc) are converted.
- Flags and traces of every board are decoded as the CAEN manuals say.

Checked on original V1725, V1730 and V1724 data. New test:
`tests/check_rollover.py`.

## v1.1

- The charge over the whole run, the run record and the settings files are
  stored in the ROOT file; gaps over 10 s without a current reading are left
  out of the charge.
- The ROOT file survives a crash of the conversion.
- Trace samples are no longer read as time stamp or energy.

## v1.0

First tagged release.
