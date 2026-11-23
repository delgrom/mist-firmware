# MiST firmware with CD console support

This branch adapts the Mega CD and PlayStation CD handlers for the MiST AT91SAM build used with compatible POSEIDON FPGA cores. The core and firmware must agree on the SPI protocol and feature flags.

## Sega CD / Mega CD

- `megacd.c` implements the virtual CDD. It sends 2352-byte sectors over SPI, reconstructs the header for cooked data sectors, and pads short reads with zeros. It handles lead-out and disc replacement and paces transfers at 75 sectors per second.
- Slot 0 is reserved for Mega CD backup RAM. Media opened from slot 0 is redirected to slot 3. Backup files are initialized in 512-byte blocks, with incomplete files removed on failure.

## PlayStation

- `user_io.c` routes PSX disc requests to slot 1 and dispatches them to `psx.c` when the core advertises `FEAT_PSX`.
- `psx.c` reads 2352-byte raw sectors from the file associated with each CUE track. It zero-fills out-of-range or failed reads, probes the disc license sector for the region, and bounds-checks SBI records.
- The BIOS is supplied separately. The current POSEIDON test setup uses a single SCPH-1001 BIOS in the NTSC-U bank.

## Shared CUE parser and build

- `cue_parser.c` handles multi-file BIN/CUE images, shares track file lookup between both readers, and checks track offsets against the backing file.
- The MiST build enables `HAVE_MEGACD`, `HAVE_PSX`, and `CUE_MULTI_FILE`, with a 2048-byte CUE filename pool. Keep the AT91SAM7S256 limit of 262144 bytes for the raw firmware binary.
- When testing changes on hardware, exercise disc mount and replacement, tracks spanning different BIN files, audio/data transitions, lead-out, and Mega CD backup RAM. FPGA video and BIOS boot require separate validation.
