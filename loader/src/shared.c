// The app's code the loader uses too: the board's pins and hardware record (the XIAO's antenna), b43's battery and USB
// sensing, its displays, and the packer. Included rather than listed as sources: they're outside this project's folder.
#include "../../src/board.c"
#undef TAG
#define TAG SENSE_TAG
#include "../../src/sense.c"
#include "../../src/display.c"
#include "../../src/lz.c"
