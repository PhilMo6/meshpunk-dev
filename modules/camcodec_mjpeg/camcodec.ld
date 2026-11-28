/* esp_new_jpeg's assembly keeps its code in .iram1 and that code's literals
   in .iram1.literal. An l32r instruction reads a literal that lies before
   it, so the literals go first. Without this the linker places the two as
   orphan sections, the literals after the code, and stops with "l32r:
   literal placed after use". */
SECTIONS
{
  .iram1 :
  {
    *(.iram1.literal .iram1.literal.*)
    *(.iram1 .iram1.*)
  }
}
INSERT AFTER .text;
