# Adaptive predictors and BMP transformation

Part of [adapt](../README.md). The adaptive predictors are optional codec
profiles. Their state is reconstructed from the decoded prefix; they require
no external model or sidecar. [MODEL.md](MODEL.md) states the synchronization
and complete-container accounting invariants.

## Implemented algorithms

The chosen normal or max model always predicts and learns from the same prefix as
the adaptive experts. The mixture combines its final bit probability with:

1. **Rates:** two probability calibration tables with update rates 1/32 and
   1/512. Each table has 16,384 hashed contexts and 33 probability bins.
   A context hashes the preceding raw byte and the current decoded bit prefix.
2. **Sparse:** two additional count predictors, using byte lags (1,3) and (2,4)
   together with the current bit prefix. Each has 16,384 hashed count pairs.
   Counts halve before increment when their sum reaches 512. The probability
   before quantization is `(n1 + 1/2)/(n0 + n1 + 1)`.
3. **Retained:** one additional calibrator drawn from four retained banks,
   each containing 2,048 contexts and 33 bins, updated at rate 1/64. After each
   completed 4,096-byte block, its byte histogram selects a bank for subsequent
   bits. Selection uses nearest L1 prototype, lowest-index tie breaking, and
   distance threshold 2,048. A novel descriptor uses a free bank or replaces
   the least recently selected bank. Prototypes remain fixed until replacement.
   Ages saturate rather than wrap.

Calibration bins are initialized lazily from the codec's algorithmically
generated squash table. They contain unsigned 16-bit probabilities. Learning
uses signed C99 division with truncation toward zero, avoiding dependence on
how a compiler shifts negative integers. Arithmetic coding consumes probabilities
clamped to 1…4095 on a denominator of 4096.

For each of the eight bit positions, expert weights begin uniformly and sum to
`W = 2^24`. With expert probability `p_i` and actual next bit `b`, the code uses:

\[
q = \operatorname{round}\left(\frac{\sum_i w_i p_i}{W}\right),\qquad
\ell_i = b p_i + (1-b)(4096-p_i),
\]

\[
v_i = \left\lfloor\frac{W w_i\ell_i}{\sum_j w_j\ell_j}\right\rfloor,
\qquad
w'_i = \left\lfloor\frac{65535v_i +
  \left\lfloor(W-v_i)/(K-1)\right\rfloor}{65536}\right\rfloor.
\]

After each rounding step its deficit is assigned to expert zero, the existing
base model. This preserves exact normalization and positive weights. Products
fit within unsigned 64-bit arithmetic. There are K=3, 5 or 6 experts.

This is a finite-precision implementation of the no-self-switch mixture with
switch probability 1/65536. The ideal real-arithmetic regret result does **not** automatically prove a bound
for this rounded
implementation. Actual arithmetic-coded container length is the acceptance
criterion. Sparse count halving and hashed collisions are also deliberate
departures from an unbounded independent KT model.

Every expert sees a shared causal history. No latent routing path privately
trains its own state. Stored/skipped bytes update the retained-state histogram
on both encoder and decoder, while predictor learning remains skipped as the
block method specifies. Segment markers reset all predictor state. The routing
descriptor necessarily lags a regime change by a block, and a bank can receive
poorly matched data during that lag.

## Reversible BMP24 transform

Eligibility is a BMP header declaring uncompressed 24-bit pixels, one plane,
an information header of at least 40 bytes, valid positive width, nonzero
signed height, and a declared file size covering the pixel extent. Top-down
and bottom-up layouts both work. Pixel offset, width and absolute row count
are carried as three little-endian 32-bit values: **12 counted bytes**.
The row stride is `4 * ceil(3 * width / 4)`, matching the BMP layout described
in [Microsoft's BITMAPINFOHEADER documentation](https://learn.microsoft.com/en-us/windows/win32/api/wingdi/ns-wingdi-bitmapinfoheader).
The codec does not call a Windows image API.

For each complete BGR pixel inside a codec block:

\[
c_x=(B_x-G_x,\ G_x,\ R_x-G_x)\pmod{256},\qquad
y_x=c_x-c_{x-1}\pmod{256}.
\]

The predecessor is zero at the first complete pixel of each row/block
intersection. Decoding adds the predecessor back, then reconstructs
`B = c[0] + G` and `R = c[2] + G`, modulo 256. Each step has an explicit
inverse, so their composition is bijective. Headers, padding, trailing bytes,
and pixels split across codec blocks pass unchanged. This avoids a cross-block
pixel buffer and keeps the transform invertible under segmentation as well.

The original BMP header is preserved in the payload, including reserved fields.
The descriptor duplicates only the information needed to locate transformed
bytes during decoding. Original-byte CRC and optional round-trip verification
run after inversion. A transform cannot discard visually insignificant data.
This implements one format-specific candidate; it does not decompress PNG/JPEG
or rewrite PDF/EPUB structures.

## Selection and resource accounting

`--adaptive auto` spools the source once and evaluates eligible candidates
sequentially. It selects the smallest complete container, including metadata,
framing and checksums, with the earlier candidate winning ties. This compares
the supported candidate menu, not every possible representation. `--verify`
checks the winning candidate before publication.

Adaptive state is charged to model memory before table and window sizing.
Only one candidate model is live at a time. Temporary disk holds the input
and candidate containers. The BMP descriptor uses three little-endian
32-bit fields for pixel offset, width and row count. Original-byte checksums
are checked after inverse transformation.

The supported format-version table is defined in [adapt.h](../adpat/c/adapt.h)
and described in the [format reference](../README.md#format). The compatibility commitment is defined in [SUPPORT.md](../SUPPORT.md). C clients initialize all sizing fields through the sizing
functions or zero-initialize the complete structure before assigning fields.

## Usage

```sh
make -C adpat/c
adpat/c/build/cadapt encode input --max --adaptive auto -9 --verify -o output.adpt
adpat/c/build/cadapt decode output.adpt -o restored
adpat/c/build/cadapt encode image.bmp --transform bmp --adaptive retained -o image.adpt
```

Encoder memory is selected with a tier. `--max-memory` is a decoder limit.

## Split blocks

Use `cadapt encode RECORD --transform split -3` for files with dense
digests. This opt-in mode selects mid with class history and period off,
set zero, and no automatic text or x86 transform. It skips the first-block
trials because the raw digest characters would bias the selection.
The budget is still caller-selected. It does not change normal, fast or max.
Older decoders reject both new versions, even if all blocks fall back.

Versions 92 and 93 use the mid header without and with metadata, respectively.
Methods 0, 1 and 2 retain their previous meanings. Methods 7, 8 and 10 are legal only
in these versions. For method 7, the ordinary block header gives original and payload
lengths. Inside the payload are two little-endian uint32 lengths (binary
bytes, uncompressed structure bytes), then the binary bytes, then the
structure. A structure that fills its declared length is literal and
observed. A shorter structure uses the ordinary 12-bit arithmetic coder
with exact consumption. Only the structure updates the predictor. The
trailer length and CRC32 always describe the original bytes.

Nonzero structure bytes are literals. A zero introduces a tag.

| Tag | Output |
| --- | --- |
| 0 | Literal zero |
| 1 | `sha256=` and 43 unpadded canonical Base64URL characters from 32 bytes |
| 2, 3 | Lowercase hexadecimal from 16 or 32 bytes respectively |
| 5, 6, 7 | As for 1, 2, 3, using a little-endian uint16 index in the structure instead of consuming binary bytes |

An index identifies a 16-byte unit from the start of this block's binary
lane. Its entire value must already have been consumed. Other tags,
incomplete markers, overruns, unused binary bytes and inconsistent lengths
are invalid. The encoder checks equality before making a reference.

For method 7 on a block of up to 256 KiB the encoder reuses the 256 KiB repeat
scan as a 4096-entry index and a 240 KiB structure buffer. Binary bytes
go directly into the framed output. The decoder expands into the existing
output block. No new block buffers are needed. The encoder declines blocks
under 512 bytes, sparse matches (under eight fields or fewer than one
twelfth of the block in distinct stored binary bytes), lanes under 256 bytes
or below seven bits of byte entropy, and layouts that fail to fit or save
space before arithmetic coding. A block declined by all three methods uses ordinary mid block
selection. Splitting beats raw storage on accepted blocks, but can lose to
a model that predicts the digest strings. Treat it as an explicit choice
for this data class, not a guarantee of smaller output.

### Path records and structured text

The encoder tries implicit cache rows (method 12), the RECORD layout (methods 8, 11 and 13), then 7, then 10,
then the regular mid block methods. Only versions 92 and 93 permit these
specialized methods.
They are opt-in and experimental. New readers retain support for method 7
and for streams from earlier releases. Builds from before the addition of
methods 8 and 10 cannot read blocks using those methods; method 11 also
requires an updated decoder. Methods 12 and 13 likewise require an updated reader.

Each candidate reuses the repeat scan, checks its layout before training
and must beat raw storage including its internal header. A rejected candidate
leaves the predictor unchanged. Only the tokens train the mid predictor.
A token payload equal to the declared token length is literal and observed.
A shorter payload is arithmetic-coded and must consume its input exactly.
The container
trailer checks the original bytes. References always stay inside the block.

#### Method 8

The accepted text consists of CRLF rows with a path followed by either
two commas or a comma, a canonical SHA-256 field, a comma and a canonical
unsigned decimal size of at most 32 bits. A block boundary can cut a row.
The block must contain at least 512 bytes of separate digests covering at
least a sixteenth of the input, with at least seven bits of byte entropy.
A path row longer than 1024 bytes or an unrecognized interior row declines
this method.

Three little-endian uint32 lengths describe the raw digest bytes,
coded file sizes and uncompressed path tokens, respectively. The payload
holds those sections in that order. Each new digest consumes 32 bytes.
Duplicate digests reference a previously consumed index. Each digest row,
including a reference, carries its own size. Its bit length (0 through 32)
uses six bits, most significant bit first, in a binary tree starting at 1.
The probability of one in units of 1/4096
is `1 + floor(4094 * (ones + 1) / (zeros + ones + 2))` using counts at
that node before observing the bit. Counts start at zero for each block.
The remaining bits after the implicit leading one use probability 1/2.

The path tokens use these byte values.

| Token | Operation |
| --- | --- |
| 0 | Reuse the next byte's count of previous directory bytes, then read literal directory bytes through a zero delimiter. Otherwise retain the previous directory. |
| 1 | At the start of a basename, copy the stem of an earlier row with empty fields. The next byte is the backward index, zero for the most recent. A stem ends before the first dot and is at most 255 bytes. |
| 2 | At the start of a row, copy a nonempty fragment with a little-endian uint16 byte length. |
| 3 through 23 | Finish a row. Subtract 3 and divide by 3. The quotient selects a suffix and the remainder selects empty fields (0), new digest (1), or a little-endian uint16 digest index (2). |
| 32 through 255 | Literal name bytes. |

Suffixes in order are the empty string, `.py`, `.pyi`, `.h`, `.hpp`,
`.pyc` and the previous empty-field row's nonempty extension starting
at its first dot. The last suffix is only valid on an empty-field row.
Directory, stem and digest histories start empty. Method 8 uses 32 KiB
of the scan for the index and 32 KiB for the number stream. The remaining
192 KiB hold tokens.

#### Method 11

The framing, digest indexes, path tokens, and mid-model training are
identical to method 8. Only the independently coded number lane differs.
Each suffix has its own bit-length tree. After the implicit leading one,
each lower bit uses a separate counter pair indexed by suffix and bit
position, with a prior of eight observations of each outcome:
`1 + floor(4094 * (ones + 8) / (zeros + ones + 16))`.
For each repeated digest index, the lane first encodes an equality flag
with its own counter pair (prior one per outcome). An equal size is copied
from that index's first occurrence; a different size is coded normally.
This preserves even inconsistent size metadata. All counts and the size
index reset at every block.

The encoder first requires the legacy method 8 layout to be eligible. It
then completes both number lanes before training the path model, choosing
method 11 only when its lane is shorter (method 8 on ties).
The digest and token lanes are identical, including their predictor state,
so the choice cannot increase the container length. The alternative number
buffer and size history fit within the per-worker stack/headroom.

Both split calibration tables retain all logical contexts but place their
rows densely in first-use order. Initialization and updates are the same
as before; only physical residency changes. The two uint16 index tables
add 256 KiB to the conservative model-memory bound. Sparse rows are
especially useful when the modeled path lane is much smaller than the
raw input. Other profiles keep their original calibration layout.

The mid predictor has its own compile-time dispatch in both scalar and
x86-64-v3 paths; unused arbiter keys are not computed. RECORD alias lookup
uses a hashed index over the same 256-entry ring (newest exact stem
first), not a linear scan. SHA-256 Base64url fields convert in groups,
with the same alphabet and canonical tail checks. The compact split
profile uses actual claims rather than speculative nibble or future-byte
prefetch plans on both sides; next-bit arbiter and calibration prefetches
remain. Its scalar memories already resolve aliases in claim order, so
the max/v3-only alias index and vector state refresh are redundant.
The split profile also skips max-only nesting, lowercase word, indirect
and related histories, keeping its word, optional class, line and recall
histories. The standard six-context split configuration computes its
live context and run hashes directly; other configurations retain the
generic path. Shadow-check builds compare the specialized hashes with
the generic calculation. A block with fewer cache-directory markers than the minimum
pair count declines method 12 before parsing rows. These optimizations
do not change the coded bytes or the format.


#### Method 12

An optional reversible transform for complete CRLF RECORD blocks with
unique paths in ascending byte order. It recognizes empty Python cache
entries of the form `dir/__pycache__/stem.cpython-TAG.pyc,,\r\n` only
when the corresponding `dir/stem.py` digest row is present in the same
block. TAG is a nonempty, one-to-eight digit tag observed in the input.
At least 24 exact pairs are required. Orphan rows, other cache tags and
unpaired source rows are retained; unsorted, duplicate-path or fragmented
blocks fall back to the ordinary RECORD layout.

The wrapper contains a little-endian uint32 compact raw length, uint16
source-mask bit count (zero means every eligible source is paired),
uint8 tag length, uint8 inner method (8 or 11, high bit signals a cold prior), the tag bytes, the optional
least-significant-bit-first bitmap, then the ordinary RECORD payload.
Unused bitmap bits must be zero. The current writer uses method 11 for the
inner block, avoiding the redundant legacy number-coder pass. Only the
inner path tokens train the model. The decoder reconstructs the derived
rows, sorts by bytewise path and merges them with the retained rows;
it rejects duplicate paths, invalid length, malformed metadata or
inconsistent mask counts. The full original bytes are protected by the
container checksum. References and the tag reset at each block.

Temporary arrays are bounded by the 256 KiB block size and an 8192-row
limit, within the existing per-worker headroom. No external files or
interpreter version are consulted. The eligibility threshold is a
heuristic, not a guarantee of a smaller archive than methods 8 or 11.

#### Method 13 and the optional cold prior in method 12

The first RECORD block of a fresh predictor can observe a frozen,
2548-byte artificial path-token sequence before encoding or decoding
the normal token lane. The sequence uses generic programming vocabulary
and invented paths, not the benchmark inputs. It is part of the wire
format (SHA-256 `bd70118dcfb14393b2e29fddeefb0f7558b0f03d58b8911540ff1008a8d18969`) and must never be modified in place. The numeric/digest lanes
are unchanged. Method 13 starts with a single inner-method byte (8 or
11), followed by that method's payload. The writer uses method 11 for
new warmed layouts, without a second legacy number-coder pass. The high bit of method 12's
inner-method byte signals the same prior. Both forms reject a nonfresh
predictor. Methods 8/11 retain their original training and byte format.

The writer applies this prior to method 12 only on original blocks of
at least 32 KiB and to ordinary RECORD blocks only when at least 32 KiB,
the recognized paths are strictly ascending, and the path token lane is
at least 8192 bytes. This bounds the amortized cold-training cost;
the decoder uses the explicit wire flags, never the writer's heuristic.

#### Method 10

The header and lane lengths follow method 7. The binary section may be
empty. Nonzero bytes are literals and a zero introduces one of these tags.

| Tag | Operation |
| --- | --- |
| 0 | Emit a literal zero. |
| 1 | Render 16 binary bytes as a lowercase UUID with 8-4-4-4-12 hexadecimal digits. |
| 2 | Copy a previous non-overlapping run of at least 64 bytes. Distance and length are little-endian uint16 values. |
| 6 through 18 | Read a little-endian uint16 backward distance and one byte biased by 128. Add that signed delta to the referenced decimal field of the tag's width, preserving leading zeros and checking the result fits. |

The encoder tracks numeric fields at the start of the first 32 comma- or
tab-separated columns. This includes integer Unix timestamps and counters.
It checks long matches byte for byte and declines exact short periods.
At least one fifth of the block must be covered by the binary lane and
the input bytes represented by copies and deltas. A nonempty binary lane
must contain at least 256 bytes and reach seven bits of byte entropy.
Telemetry reports record blocks, method-11 lanes, method-12 blocks, cold-prior blocks, omitted cache-row bytes, file-size stream bytes and field blocks
in addition to total split blocks and binary bytes.
