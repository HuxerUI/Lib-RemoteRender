# RemoteRender byte protocol

Protocol version 2 uses a reliable duplex byte stream. The client opens sessions. The server mounts the requested components and publishes their frames. The IDE launcher and the PluginKit activation adapter give each peer a fresh connection. The desktop Unix socket adapter attaches shared frames with `SCM_RIGHTS`. The Windows named pipe adapter includes a file mapping identifier in the packet.

Each packet begins with a little-endian 32-bit payload length, followed by a 32-bit message kind and a 64-bit session ID. The length covers the kind, session ID, and body, up to 1 MiB. Integers use little-endian order, coordinates use finite IEEE 754 binary32, enum tags use 32-bit integers, and booleans use one byte with value zero or one. Strings and byte vectors use a 32-bit byte count followed by their contents. An optional value starts with a one-byte presence flag. A vector of records starts with a 32-bit element count. See [protocol.h](../src/protocol.h) for ordered input and text fields.

Both peers first send `Hello` with session ID zero. The client then sends `Open` with a fresh increasing nonzero session ID. Its body contains the UTF-8 component identifier (`entry_id`), the logical width and height and output pixel scale, optional mount resource configuration (locale tag and resource display scale), requested frame format, and the live, text-input, and damage-update flags. The server resolves the identifier for that session. An open request receives the first frame or an error followed by closure.

| Kind | Value | Body after the session ID |
| --- | --- | --- |
| Hello | 1 | 32-bit protocol version, shared-frame support flag |
| Open | 2 | Entry and initial options |
| Close | 3 | Empty |
| Closed | 4 | Empty |
| Viewport | 5 | Logical width, logical height, output pixel scale |
| Visible | 6 | Visibility flag |
| RequestFrame | 7 | Empty |
| Frame | 8 | Frame info, optional pixel patch, payload byte count |
| FrameChunk | 9 | Frame ID followed by a byte vector no larger than 64 KiB |
| FrameAccepted | 10 | Complete frame ID |
| Input | 11 | Sequence, viewport revision, tagged input |
| InputResult | 12 | Sequence, dispatched flag, handled flag, consumed X and Y |
| InputFocus | 13 | Focus flag |
| Text | 14 | Optional remote text-input snapshot |
| TextEdit | 15 | Sequence and ordered command batch |
| TextResult | 16 | Sequence, producer text session ID, and edit result |
| FrameRejected | 17 | Shared frame ID to retry through the byte stream |
| Error | 18 | Error category and UTF-8 diagnostic |

An `Input` payload includes a 32-bit event tag after the sequence and viewport revision. Pointer events use tag 0, scroll events use tag 1, and key events use tag 2. All three input events share the session's ordered input sequence with text edit batches.

## Frames

Frame info contains the frame ID and viewport revision as 64-bit integers, then logical width, logical height and pixel scale as floats. These are followed by the two 32-bit pixel dimensions, the representation (PNG 0, RGBA8 1, drawing commands 2) and the transfer (byte stream 0, shared memory 1). The producer can fall back from drawing commands to RGBA8. Pixel rows start at the top and contain tightly packed straight-alpha sRGB RGBA8. Frame payloads are limited to 32 MiB and pixel extents to 4096 in each direction.

A shared frame is always a complete RGBA8 image. Both peers must advertise support in `Hello`. The producer writes the pixels before announcing the frame. The byte count is the size of the mapped image. The receiver maps and copies that range and then sends `FrameAccepted`, which allows the producer to overwrite the slot. Shared frames have no `FrameChunk` packets. If the receiver cannot access the mapping or the packet arrives without an attachment, it sends `FrameRejected`. The producer resends the same frame ID and captured pixels as a full byte-stream frame, then uses the byte stream for that session. If the producer cannot allocate a mapping, it sends the frame through the byte stream directly.

On Unix, the descriptor is attached to the first bytes of the `Frame` packet. On Windows, `LocalRenderListener` creates a byte-mode endpoint with an address of the form `\\.\pipe\huxerui-render-<32 lowercase hex digits>`. A packet with a shared frame on that pipe has a 32-bit zero marker and a 16-byte mapping identifier before the ordinary packet payload. The 32-bit length includes the marker and identifier. Open `Local\huxerui-render-frame-<identifier as lowercase hex>` with read access. The producer retains the mapping while its slot is in use. The pipe and file mapping are accessible within the creator's Windows logon session.

A full byte-stream frame has no patch. A patch carries the acknowledged base frame ID and a rectangle of 32-bit pixel X, Y, width, and height. Its payload contains tightly packed RGBA8 for that rectangle. A zero-area patch updates frame metadata while preserving all pixels. The receiver acknowledges a full frame or patch after reassembly. A changed viewport, representation, or pixel extent requires a new full baseline.

Drawing programs use ordered 32-bit operation tags with inline values and a terminating tag. The versioned operation order and fields are defined in [drawing_commands.cpp](../src/drawing_commands.cpp). Clips and transforms are balanced. Image operations carry immutable PNG, JPEG, or RGBA8 data with dimensions and density. A drawing stream contains the entire portable program for that frame.

Control can overtake pending frame chunks. Frame chunks within a session retain their order and refer to the current announced frame. The receiver discards late output after closure. Retained frame bytes and image data are owned independently of the producer's scene and shared mapping.
