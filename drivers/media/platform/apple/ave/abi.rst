.. SPDX-License-Identifier: GPL-2.0-only

Apple AVE firmware ABIs
======================

The firmware TEXT CRC chooses the wire layout. SoC match data supplies register
addresses, boot arguments and device identity. These are separate from streaming
qualification: identifying a firmware does not qualify its encoder payloads.

9003.78.0 keeps its existing boot request, host clock synchronization, command
IDs, contiguous surface descriptors and reply envelope. The KUnit oracle in
``tests/ave-9003-reference.h`` freezes the driver builders and layout from Linux
commit 23e431a98962. Tests compare every byte of AVC and HEVC Start and Process
at 1920x1080 with B-frames enabled/disabled, and 3840x2160 with B-frames enabled.
They compare both deterministic synthetic DART addresses and masked images.
The constant image tables in ave-image.c are unchanged by this refactor.

6070.11.1 is selected only for T8103 TEXT CRC a82dae1d (22G74), T6000 TEXT CRC
460c7a7c, the T6001 (M1 Max) build's 65d16c38 under the same T6000 match, or
T8112 TEXT CRC 25bfd039, with the
corresponding SoC identity. Boot, seven-channel discovery, Config,
Open, Close and scratch-confirmed Halt are implemented from the clean derived
SPEC-6070-lifecycle.md ledger. Start and ordinary Process writers implement the
clean revision-2/P1 field ledgers: fixed-capacity address banks, split output
arrays, four interleaved entropy sets, rational frame rate, one initial-QP word,
retained codec-state partitions and per-slot HEVC slice-header tables. The
session allocator provides distinct backing for every live bank and rejects
non-16-KiB-aligned IOVAs.

Streaming is enabled for one quality-first NV12 constant-quality session of
8-bit H.264 (Baseline, Main or High) with low delay: I and P pictures, two
reconstruction slots that alternate, frame widths in whole macroblocks. B
pictures, HEVC, Main 10, bit-rate modes, speed priority, standalone LRME and
Reset remain unavailable; a session asking for B pictures is encoded without
them, the others are refused. No Priority command is sent. Complete is the
normal drain barrier; Flush is reserved for cancellation before Stop and Close.
KUnit checks the 1080p and 4K fields directly from the clean ledgers and embeds
no Apple command image.

H.264 P pictures are kept as references on 6070.11.1: the Process timescale
word is written as zero for H.264 (with it nonzero every P slice had
nal_ref_idc 0 and frame_num stayed at 1, which POC type 2 does not allow), and
the Start motion lambdas at 0xff98 (full-pel search), 0xffa4 (inter mode
decision) and 0xffa8 (intra mode decision) are 64, 256 and 64. HEVC keeps its
timescale.

Per-block control map
---------------------

A Process command can point the encoder at a map with one record per block:
16 bytes for each H.264 macroblock, 32 bytes for each 32x32 HEVC coding tree
block. A record can force blocks intra, force them skipped and set their QP.
On T6050 26B123 (TEXT CRC ``d33ed3b4``) a u8 at H.264 Process +0x13ae or HEVC
Process +0x1b56 turns the map on and a u64 at +0x5890 or +0x6038 holds its
address, aligned to 64 bytes (H.264) or 128 bytes (HEVC). Other builds have not
been checked and leave ``block_map_on`` unset, which hides the intra refresh
control. ``ave-writer.c`` describes the records next to the code that fills
them.

Records are in coding order. Rows advance in groups of four (H.264) or two
(HEVC). With ``t = columns * group + column + lag * row_in_group``, where the
lag is 2 for H.264 and 1 for HEVC, records are sorted by ``t`` and then by
``row_in_group``. The order was measured by marking each block with the bits
of its record number over a run of pictures and reading the block types back
from the stream.

Two rules came out of the hardware runs. A forced skip in a key picture hangs
the encoder. HEVC only fills in unset QPs while the adaptive QP flags in
Start +0x3734 are zero.

Start +0x3760 is the throughput mode. In HEVC only modes 1 to 3 take a map.
Mode 5 hangs, whatever the search range. Mode 4 looks right alone, but after a
picture of another session in mode 3 the stream no longer decodes to what the
encoder predicted from.

Start +0x3764 selects the motion search range for both codecs. Measured reach:

===== =========== ===========
Value H.264       HEVC
===== =========== ===========
0     192x96      192x96
1     128x64      128x64
2     hangs       192x96
3     hangs       128x64
4     hangs       320x192
===== =========== ===========

With the 128x64 range, coding the 64 lines ahead of a refresh sweep intra as
well keeps damage below from being predicted back into the clean part. Every
clip tried from 720p to 2160p was then bit-exact again after one full sweep;
48 lines (H.264) and 32 lines (HEVC) were not enough.

Weighted prediction
-------------------

HEVC Start +0x9e39 is weighted_pred_flag of the PPS. The firmware finds the
weights in a pass over the picture that bit 1 of Start +0x31f8 leaves out. The
two go together: with the flag set and the pass left out, the weights are wrong
and a picture takes about twice the bits. The stream is valid either way.

QP of a picture
---------------

In a session with constant QP (Start rate control mode 3), a Process command can
bring a new QP. On T6050 26B123 (TEXT CRC ``d33ed3b4``) bit 1 of the u32 at
H.264 Process +0x1330 or HEVC Process +0x1ad8 makes the firmware read a u32 QP
at +0x133c or +0x1ae4. It applies to that picture and stays until the next
change. Read back from the slice headers, every picture had the QP of its own
command.

HEVC reference picture set 0 of the SPS
---------------------------------------

Without B-frames, T6050 26B123 writes a short-term reference picture set in each
HEVC slice header, except 2048 pictures after a key picture, where the 11-bit
picture order count is back at the value it had there. That slice names set 0 of
the SPS instead. The list is at Start +0xe0d8: a u32 count, then entries laid out
as in the 6070 command. When it is empty nothing decodes from that picture on,
so the driver puts the previous picture there. Where the place of the list has not
been checked, the driver starts a new GOP after 2048 pictures instead.

Lifecycle-only validation
-------------------------

Build with CONFIG_DEBUG_FS. On a supported 6070 device, write ``1`` (AVC) or ``2``
(HEVC) to ``/sys/kernel/debug/apple-ave-<dev>/lifecycle_test``. This synchronous operation
runs boot, Config, Open, Close and Halt, then requests runtime suspend. It does
not allocate encoding surfaces or issue Start, Process or uninit for an encoder
that was never initialized. A second write exercises a cold restart and DATA
restore. An existing session makes the operation return EBUSY.

The platform must supply the extra-0 register resource as ``extra0`` or register
resource index 3, with at least 0x24 bytes on T6000 or 0x4000 bytes on T8112.
The driver uses the translated platform resource address, maps its containing
16 KiB page through the device DMA API and puts that dynamically allocated IOVA
in Config. Platform DT/binding changes are separate from this driver change.
No fixed firmware or register IOVA is used as an ordinary DMA allocation.

Before every boot the driver checks the firmware's IOMMU translations. DATA must
match the loader-exported pre-start CRC at probe; subsequent cold boots restore
that pristine image and verify its CRC. Firmware reservations and translations
remain persistent. IPC and extra-0 mappings are per-boot resources.

Halt clears scratch0, sends ID 14 without expecting a ring reply, and waits up to
five seconds for scratch0 0x08042006. Only then does the driver stop the IOP and
check control readback. A second boot requires a runtime suspend and resume.
The DARTs can keep the shared power domain on across that transition. If
BOOT_ARG is still set, the driver retries the power cycle before releasing
stopped sessions or clearing the mailbox. A missing Halt confirmation or
failed lifecycle leaves the firmware broken and retains DMA mappings, runtime
power and the module reference. A forced unload or in-place restart is not a
recovery procedure.

Hardware acceptance remains independent of KUnit: check both SoC VCBAR readbacks,
exact hello, ring dimensions, Config/Open/Close completion IDs and status, Halt
scratch confirmation, actual power gating and a second cold boot. Encoding on
9003 requires the existing hardware regression lane; these software tests do not
establish hardware equivalence.

The 9003 runtime recovery path retains its upstream quarantine and reset-witness
checks. It is deliberately unavailable for 6070: a broken lifecycle must keep
its mappings and power until scratch-confirmed Halt can establish quiescence.
