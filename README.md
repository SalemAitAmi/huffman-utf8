# Huffman Compressor

High-performance, streaming Huffman encoder/decoder optimized for **x86-64**.

## Key improvements over V1

|
 Concern 
|
 V1 
|
 V2 
|
|
---
|
---
|
---
|
|
 File-size limit 
|
 256 KB hard cap 
|
 Unlimited (windowed streaming) 
|
|
 Tree metric 
|
`float`
 probability 
|
`uint64_t`
 frequency 
|
|
 LUT decoding 
|
 Flat, dynamic-alloc tables 
|
 Primary + extension tables with configurable 
`HWIDTH`
|
|
 Struct layout 
|
 32-bit ARM padding 
|
 32-byte nodes, 4-byte LUT entries, 8-byte codes — cache-aligned for 64-byte lines 
|
|
 Metadata 
|
 In-memory only 
|
 Embedded in 
`.huf`
 header (symbol/code-length pairs → canonical reconstruction) 
|
|
 Portability 
|
 ARM-only Makefile 
|
 Auto-detects 
`x86_64`
 for 
`-march=native`
; compiles cleanly on any POSIX / Windows platform 
|

## Building

```bash
make                # Optimized (-O3, -march=native on x86-64)
make DEBUG=1        # Debug   (-g -O0)
make PROFILE=1      # gprof   (-pg -O2)
make clean
```

## CLI

```bash
./huffman encode  input.txt  output.huf  [--hwidth 10] [--verbose] [--json codes.json]
./huffman decode  output.huf decoded.txt [--method lut|bitwise] [--hwidth 10]
./huffman bench   input.txt              [--hwidth 10]
./huffman dump    output.huf             [--json codes.json]
```

## Web UI

```bash
pip install flask
python ui/app.py          # http://localhost:5000
```

## Visualization

```bash
./huffman dump output.huf --json codes.json
python viz/visualize.py codes.json -o viz_out/ --hwidth 4
# Produces: huffman_tree.dot, huffman_tree.png (if graphviz installed), huffman_tables.html
```

## Compressed file format (`.huf`)

|
 Offset 
|
 Size 
|
 Field 
|
|
--------
|
------
|
-------
|
|
 0  
|
 4 
|
 Magic 
`HUFF`
 (LE 
`0x46465548`
) 
|
|
 4  
|
 1 
|
 Version (
`1`
) 
|
|
 5  
|
 1 
|
 Flags (reserved) 
|
|
 6  
|
 2 
|
*
n
*
 — unique symbol count 
|
|
 8  
|
 8 
|
 Original file size (bytes) 
|
|
 16 
|
 8 
|
 Compressed payload (bits) 
|
|
 24 
|
 2×
*
n
*
|
`(symbol, code_length)`
 pairs 
|
|
 24+2
*
n
*
|
 ⌈bits/8⌉ 
|
 Compressed bitstream 
|

Canonical Huffman codes are regenerated deterministically from the stored
code lengths, so the decoder never needs the original tree shape.

## Example — `abracadabra`

### Code table

|
 Symbol 
|
 Freq 
|
 Code (MSB-first) 
|
 Length 
|
|
--------
|
------
|
-------------------
|
--------
|
|
 a 
|
 5 
|
`0`
|
 1 
|
|
 r 
|
 2 
|
`10`
|
 2 
|
|
 b 
|
 2 
|
`110`
|
 3 
|
|
 c 
|
 1 
|
`1110`
|
 4 
|
|
 d 
|
 1 
|
`1111`
|
 4 
|

### Huffman tree

```
             (●)
            /   \
         a:5    (●)
               /   \
            r:2    (●)
                  /   \
               b:2    (●)
                     /   \
                  c:1    d:1
```

### Primary LUT (`HWIDTH = 4`, 16 entries, no extensions needed)

|
 Index 
|
 Bits   
|
 Symbol 
|
 Length 
|
|
-------
|
--------
|
--------
|
--------
|
|
  0 
|
`0000`
|
 a 
|
 1 
|
|
  1 
|
`0001`
|
 r 
|
 2 
|
|
  2 
|
`0010`
|
 a 
|
 1 
|
|
  3 
|
`0011`
|
 b 
|
 3 
|
|
  4 
|
`0100`
|
 a 
|
 1 
|
|
  5 
|
`0101`
|
 r 
|
 2 
|
|
  6 
|
`0110`
|
 a 
|
 1 
|
|
  7 
|
`0111`
|
 c 
|
 4 
|
|
  8 
|
`1000`
|
 a 
|
 1 
|
|
  9 
|
`1001`
|
 r 
|
 2 
|
|
 10 
|
`1010`
|
 a 
|
 1 
|
|
 11 
|
`1011`
|
 b 
|
 3 
|
|
 12 
|
`1100`
|
 a 
|
 1 
|
|
 13 
|
`1101`
|
 r 
|
 2 
|
|
 14 
|
`1110`
|
 a 
|
 1 
|
|
 15 
|
`1111`
|
 d 
|
 4 
|

### Extension-table example (`HWIDTH = 2`)

**Primary (4 entries)**

|
 Idx 
|
 Bits 
|
 Symbol 
|
 Len 
|
 Type 
|
|
-----
|
------
|
--------
|
-----
|
------
|
|
 0 
|
`00`
|
 a 
|
 1 
|
 direct 
|
|
 1 
|
`01`
|
 r 
|
 2 
|
 direct 
|
|
 2 
|
`10`
|
 a 
|
 1 
|
 direct 
|
|
 3 
|
`11`
|
 → ext 0 
|
 2 
|
 extension 
|

**Extension 0 (width = 2, 4 entries)**

|
 Idx 
|
 Bits 
|
 Symbol 
|
 Remaining len 
|
|
-----
|
------
|
--------
|
---------------
|
|
 0 
|
`00`
|
 b 
|
 1 
|
|
 1 
|
`01`
|
 c 
|
 2 
|
|
 2 
|
`10`
|
 b 
|
 1 
|
|
 3 
|
`11`
|
 d 
|
 2 
|

Codes ≤ `HWIDTH` resolve in one table lookup.  Longer codes pay one
extra lookup into a small extension table — keeping the primary table
compact and cache-resident.