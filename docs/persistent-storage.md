# Persistent storage (device spool)

The device never transmits a frame that is only in RAM. Every acquisition
frame goes through two buffers:

1. **Level 1 – in-memory queue.** A fixed-capacity SPSC ring
   (`SpscRing`) between the acquisition task and the storage task. A full
   queue rejects the push and increments an overflow counter. It does not
   overwrite queued frames.
2. **Level 2 – persistent journal.** `PersistentJournal` appends
   records to segment files on the SD card (FATFS). Only records that have
   been `fsync`'ed are visible to the replay reader, so a frame becomes
   eligible for transmission only after it is on the media.

## Layout

```text
<root>/
├── segments/
│   ├── seg-00000001.tlj
│   └── seg-00000002.tlj
└── meta/
    ├── ckpt-a.bin
    └── ckpt-b.bin
```

The source of truth for the formats is
`shared/include/thermolog/storage/journal_format.hpp`.

* **Segment header** (64 B): magic, version, segment index, boot id,
  device id, CRC-32C. Each segment holds records from exactly one boot.
* **Entry**: marker byte, length, record bytes, then a CRC-32C over the
  marker, length and record. The record (`record_codec.hpp`) has its own
  CRC as well, which is published unchanged to the backend.
* **Checkpoint**: for each boot still in the journal, the cumulative
  acknowledged sequence. Two slots are written alternately, and on start-up
  the newest valid generation wins. FATFS cannot atomically rename over an
  existing file, so an A/B scheme is used instead of write-then-rename.

## Sizing (measured from the implemented format)

| Quantity | Value |
|---|---:|
| Encoded frame record | 133 B |
| Journal entry (record + 8 B framing) | 141 B |
| Frames per 1 MiB segment | 7,436 (~12.4 min at 10 Hz) |
| 24 h of frames (864,000) | 121,824,000 B (116.2 MiB) |
| Segments per 24 h | ~117 |
| Segment headers per 24 h | ~7.4 KiB |
| Worst-case FAT cluster slack (32 KiB clusters) | ~3.6 MiB / 24 h |

The default `capacity_bytes` is 256 MiB, which is about 2.2 days of
continuous acquisition with no backend acknowledgments. Use an SD card of
at least 1 GB so there is room for filesystem metadata and wear levelling.
Gap records take 27 B per entry and only appear when frames are lost.

## Durability contract

* `append()` stores the record in a write buffer. Every
  `flush_every_records` appends (default 10, which is 1 s of frames) the buffer is
  written and `fsync`'ed. **A sudden power loss can lose the frames still in
  the buffer and the L1 queue, which is up to about 1 s plus the queue depth.** Those
  frames are never acknowledged, so the backend sees them as missing
  after the last committed sequence of that boot. They are not silently
  renumbered.
* A write interrupted mid-entry leaves a torn tail. `open()` finds the last
  entry that passes both CRCs and truncates the file there.
* A damaged entry inside a segment is skipped by resynchronising on the next
  valid entry. The skipped byte count is reported in `corrupt_bytes_skipped`.
* A segment whose header is incomplete (power lost while creating it) is
  deleted. Any other unreadable segment is renamed `*.corrupt` and kept for
  inspection.
* Losing or corrupting a checkpoint slot only causes frames the backend
  already has to be sent again. The backend deduplicates them by
  `(device_id, boot_id, sequence)`.

Sudden power-loss protection has **not** been validated on physical
hardware. SD cards can lose recently acknowledged writes when they lose
power mid-operation. The guarantees above are verified by host tests that
truncate and corrupt files directly.

## Full storage

When the spool reaches `capacity_bytes`, new frames are **refused, not
overwritten**. The journal counts them in `records_dropped_full` and
remembers the reason. When appends succeed again, typically after
acknowledgments let segments be reclaimed, a `GapRecord` with reason
`storage_full` is written in front of the next frame. The loss is then
reported end to end, never hidden.

## Reclamation

The backend acknowledges cumulatively with `(boot_id, next_expected_sequence)`.
A segment is deleted when all of its records are below that boundary and it
is not the segment currently being written. Acknowledgments that would move
backwards, or that refer to unknown boots, are ignored.

## Wear

Each flush appends about 1.4 KB and updates the FAT and directory entry once,
so a default configuration performs on the order of one metadata update per
second. Increasing `flush_every_records` reduces write amplification at the
cost of a larger loss window on power failure.
