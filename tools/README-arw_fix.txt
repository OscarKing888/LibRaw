arw_fix - Fix ARW files damaged by exiftool / Compare / Restore layout
======================================================================

1) Fix mode: Repairs the Compression tag in Sony ARW (TIFF-based) files
   that were modified by exiftool: changes tag 259 (Compression) from 7
   to 32767 (Sony ARW Compressed).

2) Compare mode: Compares the TIFF/IFD structure of two files and
   outputs a CSV diff (e.g. damaged vs good ARW) to stdout.

3) Restore mode: Restores the damaged file by using the good file's layout
   as a fixed skeleton (full template file is kept: header + IFD + metadata).
   The tool also reads the camera Model tag and applies model-specific
   restore heuristics automatically (current profiles include ILCE-1M2/A12
   and ILCE-7M5/A7M5; otherwise it falls back to a generic strategy).
   The tool replaces only the template preview/raw data slots with the bad
   file's preview/raw bytes, zero-fills any remaining bytes in those slots,
   and patches the preview/raw offset/length tags.
   If the bad preview/raw payload is larger than the template slot, the tool
   automatically appends that payload to the end of the template file and
   repoints the corresponding offset tag to the appended location.
   Segment detection:
   - Preview: IFD0 tag 513/514 (JPEGInterchangeFormat/Length)
   - RAW: auto-detected from known offset/length pairs across IFDs:
     513/514, 273/279 (StripOffsets/StripByteCounts), 324/325 (TileOffsets/TileByteCounts)
   This preserves layout bytes that may exist after preview/raw (for example,
   later IFD/metadata blocks), which can be required for full-precision load.
   Output: <bad>_restored.ARW.
   Limitation: template and bad file should be same model/resolution/layout
   family (RAW dimensions and segment structure must be compatible).
   Limitation: only single-segment payloads are supported for restore when
   using strip/tile tags (count must be 1; multi-strip/multi-tile layouts are skipped).
   - Two args:  arw_fix --restore <bad.ARW> <good.ARW>  (good = layout ref).
   - One arg:   arw_fix --restore <bad.ARW>  uses arw_fix_template.ARW
     (same dir or exe dir) as layout reference.

Usage:
  Fix:     arw_fix <input.ARW> [-v]
  Compare: arw_fix <file1> <file2>
  Restore: arw_fix --restore <bad.ARW> [good.ARW]

Fix output:
  Same directory as input, filename with _fix before extension:
  photo.ARW  ->  photo_fix.ARW
  C:\Images\a.ARW  ->  C:\Images\a_fix.ARW

Compare output (CSV to stdout):
  Redirect to save:  arw_fix bad.ARW good.ARW > diff.csv
  Columns: IFD_Index, Tag_ID, Tag_Hex, Tag_Meaning, Type, Count, Value_File1, Value_File2, Status, Note
  Tag_Meaning: human-readable name for the tag (e.g. Compression, ImageWidth); empty if unknown
  Status: Same | Different | Only_in_File1 | Only_in_File2
  Note: e.g. exiftool_damage_7_vs_32767 when Compression (259) differs 7 vs 32767

Restore (layout = good file that opens in Sony Imaging Edge Viewer):
  Two files:  arw_fix --restore "DSC04651.ARW" "DSC04651 2.ARW"  -> DSC04651_restored.ARW
  One file:   Copy "DSC04651 2.ARW" to arw_fix_template.ARW (once). Then:
              arw_fix --restore "DSC04651.ARW"  -> DSC04651_restored.ARW
  Template is looked up in current directory, then in the exe's directory.

Options:
  -v, --verbose   Print details (fix/restore mode).

Build (no LibRaw dependency):
  GCC/MinGW:  g++ -O2 -o arw_fix tools/arw_fix.cpp
  From LibRaw tree (GNU make):
    make bin/arw_fix
  From LibRaw tree (MSVC Makefile.msvc):
    nmake -f Makefile.msvc bin\arw_fix.exe
