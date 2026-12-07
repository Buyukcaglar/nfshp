/* Room after the code segment for vita-elf-create's SCE tables (module info, imports,
   exports: about 3 KB). It appends them right after the segment's end and needs the data
   segment to start beyond them; the default layout starts it at the next 4 KB boundary, so a
   build whose code ended within 3 KB of one could not be converted: the SDK's tool corrupted
   its heap and crashed (7 Dec), current vita-toolchain says "segment 1 overlaps". Skipping
   8 KB of addresses after the last code section always leaves the room; nothing is added to
   the file. */
SECTIONS
{
  . = . + 0x2000;
}
INSERT AFTER .eh_frame;
