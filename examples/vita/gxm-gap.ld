/* vita-elf-create appends import metadata to the executable segment.
   Reserve a page before the writable segment even near page boundaries. */
SECTIONS { . = . + 0x1000; } INSERT AFTER .eh_frame;
