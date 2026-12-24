/*
 * face_text: embedded 8x16 ASCII bitmap font (generated from DejaVuSansMono-Bold)
 * and rounded translucent speech bubble / caption banner / toast renderer.
 */
#include "face_text.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GLYPH_W      8
#define GLYPH_H      16
#define ICON_W       16
#define ICON_H       16
#define MAX_LINES    4
#define MAX_LINE_LEN 224

static const uint8_t s_font8x16[95][16] = {
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0x20   */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00 }, /* 0x21 ! */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x64, 0x64, 0x64, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0x22 " */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x16, 0x16, 0x7F, 0x34, 0x2C, 0xFE, 0x68, 0x58, 0x00, 0x00 }, /* 0x23 # */
    { 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x3C, 0x7C, 0x78, 0x3C, 0x1E, 0x5E, 0x7E, 0x3C, 0x18, 0x18 }, /* 0x24 $ */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0xD0, 0xD0, 0x76, 0x18, 0x4E, 0x0B, 0x0B, 0x0E, 0x00, 0x00 }, /* 0x25 % */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x38, 0x64, 0x70, 0x30, 0x7B, 0xDF, 0xCF, 0xEE, 0x7F, 0x00, 0x00 }, /* 0x26 & */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0x27 ' */
    { 0x00, 0x00, 0x00, 0x0C, 0x18, 0x18, 0x18, 0x30, 0x30, 0x30, 0x30, 0x18, 0x18, 0x18, 0x0C, 0x00 }, /* 0x28 ( */
    { 0x00, 0x00, 0x00, 0x30, 0x10, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x10, 0x30, 0x00 }, /* 0x29 ) */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x5E, 0x3C, 0x3C, 0x5E, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0x2A * */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0xFF, 0xFF, 0x18, 0x18, 0x18, 0x00, 0x00 }, /* 0x2B + */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x30 }, /* 0x2C , */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x3C, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0x2D - */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00 }, /* 0x2E . */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x06, 0x0C, 0x0C, 0x08, 0x18, 0x10, 0x30, 0x20, 0x60, 0x40 }, /* 0x2F / */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x6E, 0x66, 0x7E, 0x7E, 0x66, 0x66, 0x6E, 0x3C, 0x00, 0x00 }, /* 0x30 0 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x78, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00, 0x00 }, /* 0x31 1 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x4E, 0x06, 0x0E, 0x0C, 0x18, 0x30, 0x60, 0x7E, 0x00, 0x00 }, /* 0x32 2 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x46, 0x06, 0x3C, 0x0E, 0x06, 0x06, 0x4E, 0x7C, 0x00, 0x00 }, /* 0x33 3 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x1C, 0x3C, 0x6C, 0x6C, 0x7E, 0x0C, 0x0C, 0x0C, 0x00, 0x00 }, /* 0x34 4 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7E, 0x60, 0x60, 0x7C, 0x4E, 0x06, 0x06, 0x4E, 0x3C, 0x00, 0x00 }, /* 0x35 5 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x72, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00, 0x00 }, /* 0x36 6 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7E, 0x0E, 0x0C, 0x0C, 0x1C, 0x18, 0x18, 0x30, 0x30, 0x00, 0x00 }, /* 0x37 7 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x66, 0x66, 0x3C, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00, 0x00 }, /* 0x38 8 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x6E, 0x66, 0x66, 0x6E, 0x3E, 0x06, 0x4C, 0x38, 0x00, 0x00 }, /* 0x39 9 */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00 }, /* 0x3A : */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x30 }, /* 0x3B ; */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x1E, 0x78, 0xE0, 0x78, 0x1E, 0x02, 0x00, 0x00 }, /* 0x3C < */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFE, 0xFE, 0x00, 0xFE, 0xFE, 0x00, 0x00, 0x00 }, /* 0x3D = */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x78, 0x1E, 0x06, 0x1E, 0x78, 0xC0, 0x00, 0x00 }, /* 0x3E > */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x66, 0x06, 0x0C, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00 }, /* 0x3F ? */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x62, 0x5E, 0xD2, 0xF2, 0xB2, 0xF2, 0xD2, 0x5E, 0x62, 0x3E }, /* 0x40 @ */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x38, 0x3C, 0x3C, 0x3C, 0x64, 0x7E, 0x66, 0x46, 0xC3, 0x00, 0x00 }, /* 0x41 A */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7C, 0x66, 0x66, 0x66, 0x7C, 0x66, 0x66, 0x66, 0x7E, 0x00, 0x00 }, /* 0x42 B */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x1C, 0x32, 0x60, 0x60, 0x60, 0x60, 0x60, 0x32, 0x1C, 0x00, 0x00 }, /* 0x43 C */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7C, 0x6E, 0x66, 0x66, 0x66, 0x66, 0x66, 0x6E, 0x7C, 0x00, 0x00 }, /* 0x44 D */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7E, 0x60, 0x60, 0x60, 0x7E, 0x60, 0x60, 0x60, 0x7E, 0x00, 0x00 }, /* 0x45 E */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7E, 0x60, 0x60, 0x60, 0x7E, 0x60, 0x60, 0x60, 0x60, 0x00, 0x00 }, /* 0x46 F */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x72, 0x60, 0x60, 0x6E, 0x66, 0x66, 0x76, 0x3E, 0x00, 0x00 }, /* 0x47 G */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x66, 0x66, 0x66, 0x7E, 0x66, 0x66, 0x66, 0x66, 0x00, 0x00 }, /* 0x48 H */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00, 0x00 }, /* 0x49 I */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3E, 0x0E, 0x0E, 0x0E, 0x0E, 0x0E, 0x0E, 0x4C, 0x7C, 0x00, 0x00 }, /* 0x4A J */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x6E, 0x7C, 0x78, 0x78, 0x6C, 0x6C, 0x66, 0x67, 0x00, 0x00 }, /* 0x4B K */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x7E, 0x00, 0x00 }, /* 0x4C L */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0xE6, 0xEE, 0xFE, 0xFE, 0xDE, 0xDA, 0xC2, 0xC2, 0xC2, 0x00, 0x00 }, /* 0x4D M */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x66, 0x76, 0x76, 0x7E, 0x6E, 0x6E, 0x6E, 0x66, 0x00, 0x00 }, /* 0x4E N */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x66, 0x66, 0x66, 0xE6, 0x66, 0x66, 0x66, 0x3C, 0x00, 0x00 }, /* 0x4F O */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x7C, 0x60, 0x60, 0x60, 0x00, 0x00 }, /* 0x50 P */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x66, 0x66, 0x66, 0xE6, 0x66, 0x66, 0x66, 0x3C, 0x0E, 0x04 }, /* 0x51 Q */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7C, 0x6E, 0x66, 0x66, 0x6E, 0x7C, 0x6C, 0x66, 0x67, 0x00, 0x00 }, /* 0x52 R */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x66, 0x60, 0x70, 0x3C, 0x0E, 0x06, 0x46, 0x3C, 0x00, 0x00 }, /* 0x53 S */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0xFE, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00 }, /* 0x54 T */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00, 0x00 }, /* 0x55 U */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0xC6, 0x66, 0x66, 0x66, 0x6C, 0x3C, 0x3C, 0x3C, 0x38, 0x00, 0x00 }, /* 0x56 V */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0xC3, 0xC3, 0xDB, 0xDB, 0xFE, 0x7E, 0x7E, 0x66, 0x66, 0x00, 0x00 }, /* 0x57 W */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0xE6, 0x66, 0x3C, 0x3C, 0x18, 0x3C, 0x3C, 0x66, 0xE6, 0x00, 0x00 }, /* 0x58 X */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0xC7, 0x66, 0x6E, 0x3C, 0x38, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00 }, /* 0x59 Y */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x7E, 0x06, 0x0E, 0x1C, 0x18, 0x38, 0x70, 0x60, 0x7F, 0x00, 0x00 }, /* 0x5A Z */
    { 0x00, 0x00, 0x00, 0x1C, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x1C, 0x00 }, /* 0x5B [ */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x60, 0x20, 0x30, 0x10, 0x18, 0x08, 0x0C, 0x0C, 0x06, 0x06 }, /* 0x5C backslash */
    { 0x00, 0x00, 0x00, 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x38, 0x00 }, /* 0x5D ] */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x3C, 0x6E, 0x46, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0x5E ^ */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF }, /* 0x5F _ */
    { 0x00, 0x00, 0x00, 0x00, 0x30, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0x60 ` */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x46, 0x06, 0x7E, 0x66, 0x66, 0x7E, 0x00, 0x00 }, /* 0x61 a */
    { 0x00, 0x00, 0x00, 0x60, 0x60, 0x60, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x7C, 0x00, 0x00 }, /* 0x62 b */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x32, 0x60, 0x60, 0x60, 0x72, 0x3C, 0x00, 0x00 }, /* 0x63 c */
    { 0x00, 0x00, 0x00, 0x06, 0x06, 0x06, 0x06, 0x3E, 0x6E, 0x66, 0xE6, 0x66, 0x6E, 0x3E, 0x00, 0x00 }, /* 0x64 d */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x66, 0x66, 0xFE, 0x60, 0x62, 0x3C, 0x00, 0x00 }, /* 0x65 e */
    { 0x00, 0x00, 0x00, 0x1E, 0x18, 0x18, 0x18, 0x7E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x00 }, /* 0x66 f */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3E, 0x6E, 0x66, 0x66, 0x66, 0x6E, 0x3E, 0x06, 0x4E }, /* 0x67 g */
    { 0x00, 0x00, 0x00, 0x60, 0x60, 0x60, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x00, 0x00 }, /* 0x68 h */
    { 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x78, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7F, 0x00, 0x00 }, /* 0x69 i */
    { 0x00, 0x00, 0x00, 0x1C, 0x1C, 0x00, 0x00, 0x3C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x18, 0x18 }, /* 0x6A j */
    { 0x00, 0x00, 0x00, 0x60, 0x60, 0x60, 0x60, 0x66, 0x6C, 0x78, 0x78, 0x6C, 0x66, 0x66, 0x00, 0x00 }, /* 0x6B k */
    { 0x00, 0x00, 0x00, 0xF0, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x18, 0x1E, 0x00, 0x00 }, /* 0x6C l */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFE, 0xDA, 0xDA, 0xDA, 0xDA, 0xDA, 0xDA, 0x00, 0x00 }, /* 0x6D m */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x00, 0x00 }, /* 0x6E n */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00, 0x00 }, /* 0x6F o */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x7C, 0x60, 0x60 }, /* 0x70 p */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3E, 0x6E, 0x66, 0xE6, 0x66, 0x6E, 0x3E, 0x06, 0x06 }, /* 0x71 q */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3E, 0x38, 0x30, 0x30, 0x30, 0x30, 0x30, 0x00, 0x00 }, /* 0x72 r */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x64, 0x70, 0x3C, 0x0E, 0x46, 0x3C, 0x00, 0x00 }, /* 0x73 s */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x38, 0x38, 0x7E, 0x38, 0x38, 0x38, 0x38, 0x38, 0x1E, 0x00, 0x00 }, /* 0x74 t */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x66, 0x66, 0x66, 0x66, 0x6E, 0x3E, 0x00, 0x00 }, /* 0x75 u */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x66, 0x66, 0x2C, 0x3C, 0x3C, 0x38, 0x00, 0x00 }, /* 0x76 v */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC3, 0xC3, 0xDA, 0x5A, 0x7E, 0x7E, 0x66, 0x00, 0x00 }, /* 0x77 w */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x3C, 0x3C, 0x18, 0x3C, 0x7E, 0x66, 0x00, 0x00 }, /* 0x78 x */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xE6, 0x66, 0x66, 0x3C, 0x3C, 0x3C, 0x18, 0x18, 0x38 }, /* 0x79 y */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7E, 0x0E, 0x1C, 0x18, 0x38, 0x70, 0x7E, 0x00, 0x00 }, /* 0x7A z */
    { 0x00, 0x00, 0x00, 0x0E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x70, 0x18, 0x18, 0x18, 0x18, 0x1E, 0x00 }, /* 0x7B { */
    { 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18 }, /* 0x7C | */
    { 0x00, 0x00, 0x00, 0x70, 0x18, 0x18, 0x18, 0x18, 0x18, 0x0E, 0x18, 0x18, 0x18, 0x18, 0x70, 0x00 }, /* 0x7D } */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x72, 0x0E, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 0x7E ~ */
};

/* ---- UTF-8 smart punctuation 8x16 glyphs ---- */

typedef struct {
    uint32_t cp;
    uint8_t rows[16];
} extra_glyph_t;

static const extra_glyph_t s_extra_glyphs[] = {
    /* U+00A0 NO-BREAK SPACE */
    { 0x00A0u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
    /* U+00B0 ° DEGREE SIGN */
    { 0x00B0u, { 0x00,0x00,0x00,0x00,0x3C,0x66,0x66,0x66,0x3C,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
    /* U+00B7 · MIDDLE DOT */
    { 0x00B7u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x3C,0x18,0x00,0x00,0x00,0x00,0x00 } },
    /* U+00D7 × MULTIPLICATION SIGN */
    { 0x00D7u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x66,0x3C,0x18,0x18,0x3C,0x66,0x00,0x00,0x00 } },
    /* U+2013 – EN DASH */
    { 0x2013u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x7E,0x7E,0x00,0x00,0x00,0x00,0x00 } },
    /* U+2014 — EM DASH */
    { 0x2014u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF,0xFF,0x00,0x00,0x00,0x00,0x00 } },
    /* U+2018 ‘ LEFT SINGLE QUOTATION MARK */
    { 0x2018u, { 0x00,0x00,0x00,0x00,0x1C,0x38,0x38,0x30,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
    /* U+2019 ’ RIGHT SINGLE QUOTATION MARK */
    { 0x2019u, { 0x00,0x00,0x00,0x00,0x18,0x38,0x18,0x30,0x20,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
    /* U+201C “ LEFT DOUBLE QUOTATION MARK */
    { 0x201Cu, { 0x00,0x00,0x00,0x00,0x33,0x66,0x66,0x66,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
    /* U+201D ” RIGHT DOUBLE QUOTATION MARK */
    { 0x201Du, { 0x00,0x00,0x00,0x00,0x66,0x66,0x66,0xCC,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 } },
    /* U+2022 • BULLET */
    { 0x2022u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x3C,0x7E,0x3C,0x18,0x00,0x00,0x00,0x00 } },
    /* U+2026 … HORIZONTAL ELLIPSIS */
    { 0x2026u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xDB,0xDB,0x00,0x00 } },
    /* U+2190 ← LEFTWARDS ARROW */
    { 0x2190u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x10,0x30,0x60,0xFF,0xFF,0x60,0x30,0x10,0x00,0x00 } },
    /* U+2191 ↑ UPWARDS ARROW */
    { 0x2191u, { 0x00,0x00,0x00,0x00,0x00,0x18,0x3C,0x7E,0xDB,0x18,0x18,0x18,0x18,0x18,0x00,0x00 } },
    /* U+2192 → RIGHTWARDS ARROW */
    { 0x2192u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x08,0x0C,0x06,0xFF,0xFF,0x06,0x0C,0x08,0x00,0x00 } },
    /* U+2193 ↓ DOWNWARDS ARROW */
    { 0x2193u, { 0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x18,0x18,0x18,0xDB,0x7E,0x3C,0x18,0x00,0x00 } },
    /* U+2605 ★ BLACK STAR */
    { 0x2605u, { 0x00,0x00,0x00,0x00,0x00,0x18,0x18,0xFF,0x7E,0x3C,0x7E,0x66,0xC3,0x00,0x00,0x00 } },
    /* U+2606 ☆ WHITE STAR */
    { 0x2606u, { 0x00,0x00,0x00,0x00,0x00,0x18,0x24,0xFF,0x42,0x24,0x42,0x99,0xC3,0x00,0x00,0x00 } },
    /* U+2665 ♥ BLACK HEART SUIT */
    { 0x2665u, { 0x00,0x00,0x00,0x00,0x00,0x00,0x66,0xFF,0xFF,0xFF,0x7E,0x3C,0x18,0x00,0x00,0x00 } },
    /* U+2713 ✓ CHECK MARK */
    { 0x2713u, { 0x00,0x00,0x00,0x00,0x00,0x03,0x06,0x0C,0x0C,0xD8,0xF8,0x70,0x70,0x20,0x00,0x00 } },
    /* U+2714 ✔ HEAVY CHECK MARK */
    { 0x2714u, { 0x00,0x00,0x00,0x00,0x00,0x03,0x07,0x0E,0x1C,0xDC,0xF8,0xF0,0x70,0x20,0x00,0x00 } },
    /* U+2717 ✗ BALLOT X */
    { 0x2717u, { 0x00,0x00,0x00,0x00,0x00,0xC3,0xE7,0x7E,0x3C,0x18,0x3C,0x7E,0xE7,0xC3,0x00,0x00 } },
    /* U+2718 ✘ HEAVY BALLOT X */
    { 0x2718u, { 0x00,0x00,0x00,0x00,0x00,0xC3,0xE7,0x7E,0x3C,0x3C,0x7E,0xE7,0xE7,0xC3,0x00,0x00 } },
};

/* ---- Inline 16x16 multi-color bitmap icons ---- */

typedef struct {
    uint32_t cp;
    const char *rows[16];
} color_icon_t;

static uint32_t icon_palette_rgb(char ch)
{
    switch (ch) {
    case 'Y': return 0xFACC15u; /* yellow */
    case 'A': return 0xF59E0Bu; /* amber */
    case 'O': return 0xF97316u; /* orange */
    case 'R': return 0xEF4444u; /* red */
    case 'D': return 0xB91C1Cu; /* deep red */
    case 'G': return 0x22C55Eu; /* emerald green */
    case 'E': return 0x15803Du; /* dark green */
    case 'C': return 0x38BDF8u; /* sky cyan */
    case 'B': return 0x2563EBu; /* royal blue */
    case 'S': return 0x94A3B8u; /* cool silver */
    case 'M': return 0x475569u; /* slate gray */
    case 'K': return 0x1E293Bu; /* charcoal dark */
    case 'W': return 0xF8FAFCu; /* crisp white */
    case 'P': return 0xFB7185u; /* rosy pink */
    case 'L': return 0xFEF08Au; /* pale lemon highlight */
    default:  return 0u;
    }
}

static const color_icon_t s_icon_smile = {
    0x1F600u, {
        "................",
        ".....YYYYYY.....",
        "...YYLLLLYYYY...",
        "..YYLYYYYYYYYA..",
        ".YYYYYYYYYYYYAA.",
        ".YYYKKYYYYKKYAA.",
        ".YYYKKYYYYKKYAA.",
        ".YYYYYYYYYYYYAA.",
        ".YYPYYYYYYYYPAA.",
        ".YYYKWWWWWWKYAA.",
        "..YYYKWWWWKYAA..",
        "..YYYYKKKKYYAA..",
        "...YYYYYYYYAA...",
        ".....AAAAAA.....",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_blush = {
    0x1F60Au, {
        "................",
        ".....YYYYYY.....",
        "...YYLLLLYYYY...",
        "..YYLYYYYYYYYA..",
        ".YYYYYYYYYYYYAA.",
        ".YYYKYYYYYYKYAA.",
        ".YYKYKYYYYKYKAA.",
        ".YYYYYYYYYYYYAA.",
        ".YPPYYYYYYYYPPA.",
        ".YPPYKYKKYKYPP..",
        "..YYYYKKKKYYAA..",
        "..YYYYYYYYYYAA..",
        "...YYYYYYYYAA...",
        ".....AAAAAA.....",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_fire = {
    0x1F525u, {
        "................",
        ".......O........",
        "......OO........",
        ".....OOO...O....",
        ".....OOOO.OO....",
        "....OOAAOOOO....",
        "...OOAAAAOOO....",
        "...OOAYYAAOO....",
        "..OOAAYYAAOOO...",
        "..OOAYLLYAAOO...",
        "..OOAYLLYAAOO...",
        "..ROOAYYAAOOR...",
        "...ROOAAAOOOR...",
        "....RROOOORR....",
        ".....RRRRRR.....",
        "................",
    }
};

static const color_icon_t s_icon_rocket = {
    0x1F680u, {
        "................",
        "...........RR...",
        "..........RRRR..",
        ".........RRWWR..",
        "........RWWWW...",
        ".......WWCCWW...",
        "......WWCCWW....",
        ".....WWWWWW.....",
        "....RWWWWWS.....",
        "...RRWWWWS......",
        "...RWWWWW.......",
        "...O.WWRR.......",
        "..OY..RRR.......",
        ".OOY............",
        ".OO.............",
        "................",
    }
};

static const color_icon_t s_icon_check = {
    0x2705u, {
        "................",
        "..EEEEEEEEEEEE..",
        ".EGGGGGGGGGGGGE.",
        ".EGGGGGGGGGGGGE.",
        ".EGGGGGGGGGWGGE.",
        ".EGGGGGGGGWWGGE.",
        ".EGGGGGGGWWGGGE.",
        ".EGGWGGGWWGGGGE.",
        ".EGGWWGWWGGGGGE.",
        ".EGGGWWWGGGGGGE.",
        ".EGGGGWGGGGGGGE.",
        ".EGGGGGGGGGGGGE.",
        ".EGGGGGGGGGGGGE.",
        "..EEEEEEEEEEEE..",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_cross = {
    0x274Cu, {
        "................",
        "................",
        "..RR........RR..",
        "..RRR......RRR..",
        "...RRR....RRR...",
        "....RRR..RRR....",
        ".....RRRRRR.....",
        "......RRRR......",
        "......RRRR......",
        ".....RRRRRR.....",
        "....RRR..RRR....",
        "...RRR....RRR...",
        "..DDD......DDD..",
        "..DD........DD..",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_warn = {
    0x26A0u, {
        "................",
        ".......AA.......",
        "......AYYA......",
        "......AYYA......",
        ".....AYYYYA.....",
        ".....AYKKYA.....",
        "....AYYKKYYA....",
        "....AYYKKYYA....",
        "...AYYYKKYYYA...",
        "...AYYYKKYYYA...",
        "..AYYYYYYYYYYA..",
        "..AYYYYKKYYYYA..",
        ".AYYYYYKKYYYYYA.",
        ".AAAAAAAAAAAAAA.",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_bulb = {
    0x1F4A1u, {
        "................",
        ".....YYYYYY.....",
        "...YYLLLLLLYY...",
        "..YYLLYYYYLLYY..",
        "..YYLYYYYYYLYY..",
        "..YYYYYYYYYYYY..",
        "..YYYYYYYYYYYY..",
        "...YYYYYYYYYY...",
        "....YYYYYYYY....",
        ".....YYYYYY.....",
        ".....SSSSSS.....",
        ".....MMMMMM.....",
        ".....SSSSSS.....",
        "......MMMM......",
        ".......MM.......",
        "................",
    }
};

static const color_icon_t s_icon_party = {
    0x1F389u, {
        "................",
        "......R...C.....",
        "....G...R...Y...",
        "......C...G.....",
        "........Y...R...",
        ".....OO.........",
        "....OAAO...C....",
        "....OYYAO.......",
        "...OAAYYAO......",
        "...OYYAAO.......",
        "..OAAYYO........",
        "..OYYAO.........",
        ".OAAO...........",
        ".OO.............",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_heart = {
    0x2764u, {
        "................",
        "................",
        "..RRRR....RRRR..",
        ".RRPPRR..RRRRRR.",
        ".RRPRRRRRRRRRRD.",
        ".RRRRRRRRRRRRRD.",
        ".RRRRRRRRRRRRRD.",
        "..RRRRRRRRRRRD..",
        "...RRRRRRRRRD...",
        "....RRRRRRRD....",
        ".....RRRRRD.....",
        "......RRRD......",
        ".......RD.......",
        "................",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_star = {
    0x2B50u, {
        "................",
        ".......YY.......",
        ".......YY.......",
        "......YLLY......",
        "......YYYY......",
        ".YYYYYYYYYYYYYY.",
        "..YYYYLLYYYYAA..",
        "...YYYYYYYYAA...",
        "....YYYYYYAA....",
        "....YYYYYYAA....",
        "...YYYYYYYYAA...",
        "...YYYY..YYAA...",
        "..YYY......AAA..",
        "..YY........AA..",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_thumbs = {
    0x1F44Du, {
        "................",
        "........YY......",
        ".......YYY......",
        ".......YYY......",
        "......YYYY......",
        ".BBB..YYYYYYY...",
        ".BBB.YYYYYYYYA..",
        ".BBB.YYYYYYYYA..",
        ".BBB.YYYYYYYYA..",
        ".BBB.YYYYYYYYA..",
        ".BBB.YYYYYYYA...",
        ".BBB.YYYYYYAA...",
        ".BBB..AAAAAA....",
        "................",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_think = {
    0x1F914u, {
        "................",
        ".....YYYYYY.....",
        "...YYLLLLYYYY...",
        "..YYKYYYYYYKYA..",
        ".YYYYYYYYYYYYAA.",
        ".YYYKKYYYYKKYAA.",
        ".YYYKKYYYYKKYAA.",
        ".YYYYYYYYYYYYAA.",
        ".YYYYYYYYYYYYAA.",
        ".YYYYYKKKKYYYAA.",
        "..YYYYYYYYYYAA..",
        "..AAAAMYYYYYAA..",
        "..AAAMMMYYYYA...",
        "....AMMMAAAA....",
        ".....MMM........",
        "................",
    }
};

static const color_icon_t s_icon_eyes = {
    0x1F440u, {
        "................",
        "................",
        "................",
        "..WWWW....WWWW..",
        ".WWWWWW..WWWWWW.",
        ".WWWWWKK.WWWWWKK",
        ".WWWWKKK.WWWWKKK",
        ".WWWWKCK.WWWWKCK",
        ".WWWWKKK.WWWWKKK",
        ".WWWWWW..WWWWWW.",
        "..WWWW....WWWW..",
        "................",
        "................",
        "................",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_mic = {
    0x1F3A4u, {
        "................",
        "......SSSS......",
        ".....SWWWWS.....",
        ".....SMSSMS.....",
        ".....SWWWWS.....",
        ".....SMSSMS.....",
        ".....SSSSSS.....",
        "...C.CCCCCC.C...",
        "...C..MMMM..C...",
        "....CC....CC....",
        "......CCCC......",
        ".......MM.......",
        ".......MM.......",
        ".....MMMMMM.....",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_cam = {
    0x1F4F7u, {
        "................",
        "................",
        ".....MMMMMM.....",
        "....MMSSSSMM....",
        ".MMMMMMMMMMMMMM.",
        ".MMSSMMMMMMRRMM.",
        ".MMMMMCCCCMMMMM.",
        ".MMMMCCWWCCMMMM.",
        ".MMMMCCWCCCMMMM.",
        ".MMMMCCBBCCMMMM.",
        ".MMMMMCCCCMMMMM.",
        ".MMMMMMMMMMMMMM.",
        ".MMMMMMMMMMMMMM.",
        "................",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_bolt = {
    0x26A1u, {
        "................",
        "........YYY.....",
        ".......YYLY.....",
        "......YYLY......",
        ".....YYLY.......",
        "....YYLY........",
        "...YYLLLLYYA....",
        "...YYYYYYYYA....",
        ".......YYYA.....",
        "......YYYA......",
        ".....YYYA.......",
        "....YYYA........",
        "...YYYA.........",
        "...YYA..........",
        "................",
        "................",
    }
};

static const color_icon_t s_icon_robot = {
    0x1F916u, {
        "................",
        ".......CC.......",
        ".......SS.......",
        "...SSSSSSSSSS...",
        "..SSMMMMMMMMSS..",
        ".BSMMMMMMMMMMSB.",
        ".BSMCCMMMMCCMSB.",
        ".BSMCWMMMMCWMSB.",
        ".BSMMMMMMMMMMSB.",
        "..SMMWWWWWWMMS..",
        "..SMMWKWWKWMMS..",
        "..SSMMMMMMMMSS..",
        "...SSSSSSSSSS...",
        ".....M....M.....",
        "................",
        "................",
    }
};

static bool is_zero_width_cp(uint32_t cp)
{
    return cp == 0xFE0Eu || cp == 0xFE0Fu || cp == 0x200Du || cp == 0x200Bu;
}

static const color_icon_t *find_color_icon(uint32_t cp)
{
    switch (cp) {
    case 0x1F600u: /* 😀 */
    case 0x1F603u: /* 😃 */
    case 0x1F604u: /* 😄 */
    case 0x1F642u: /* 🙂 */
        return &s_icon_smile;
    case 0x1F60Au: /* 😊 */
        return &s_icon_blush;
    case 0x1F525u: /* 🔥 */
        return &s_icon_fire;
    case 0x1F680u: /* 🚀 */
        return &s_icon_rocket;
    case 0x2705u:  /* ✅ */
        return &s_icon_check;
    case 0x274Cu:  /* ❌ */
        return &s_icon_cross;
    case 0x26A0u:  /* ⚠️ */
        return &s_icon_warn;
    case 0x1F4A1u: /* 💡 */
        return &s_icon_bulb;
    case 0x1F389u: /* 🎉 */
        return &s_icon_party;
    case 0x2764u:  /* ❤️ */
        return &s_icon_heart;
    case 0x2B50u:  /* ⭐ */
        return &s_icon_star;
    case 0x1F44Du: /* 👍 */
        return &s_icon_thumbs;
    case 0x1F914u: /* 🤔 */
        return &s_icon_think;
    case 0x1F440u: /* 👀 */
        return &s_icon_eyes;
    case 0x1F3A4u: /* 🎤 */
        return &s_icon_mic;
    case 0x1F4F7u: /* 📷 */
        return &s_icon_cam;
    case 0x26A1u:  /* ⚡ */
        return &s_icon_bolt;
    case 0x1F916u: /* 🤖 */
        return &s_icon_robot;
    default:
        return NULL;
    }
}

static const uint8_t *find_glyph_rows(uint32_t cp)
{
    if (cp >= 0x20u && cp <= 0x7Eu) {
        return s_font8x16[cp - 0x20u];
    }
    const size_t n = sizeof(s_extra_glyphs) / sizeof(s_extra_glyphs[0]);
    for (size_t i = 0; i < n; i++) {
        if (s_extra_glyphs[i].cp == cp) {
            return s_extra_glyphs[i].rows;
        }
    }
    return s_font8x16['?' - 0x20];
}

uint32_t face_text_next_cp(const char **p)
{
    if (p == NULL || *p == NULL || **p == '\0') {
        return 0u;
    }
    const unsigned char *s = (const unsigned char *)(*p);
    const unsigned char b0 = s[0];
    if (b0 < 0x80u) {
        *p = (const char *)(s + 1);
        return (uint32_t)b0;
    }
    if ((b0 & 0xE0u) == 0xC0u) {
        const unsigned char b1 = s[1];
        if ((b1 & 0xC0u) == 0x80u) {
            const uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
            if (cp >= 0x80u) {
                *p = (const char *)(s + 2);
                return cp;
            }
        }
        *p = (const char *)(s + 1);
        return 0xFFFDu;
    }
    if ((b0 & 0xF0u) == 0xE0u) {
        const unsigned char b1 = s[1];
        if ((b1 & 0xC0u) == 0x80u) {
            const unsigned char b2 = s[2];
            if ((b2 & 0xC0u) == 0x80u) {
                const uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                                    ((uint32_t)(b1 & 0x3Fu) << 6) |
                                    (uint32_t)(b2 & 0x3Fu);
                if (cp >= 0x800u && (cp < 0xD800u || cp > 0xDFFFu)) {
                    *p = (const char *)(s + 3);
                    return cp;
                }
            }
        }
        *p = (const char *)(s + 1);
        return 0xFFFDu;
    }
    if ((b0 & 0xF8u) == 0xF0u) {
        const unsigned char b1 = s[1];
        if ((b1 & 0xC0u) == 0x80u) {
            const unsigned char b2 = s[2];
            if ((b2 & 0xC0u) == 0x80u) {
                const unsigned char b3 = s[3];
                if ((b3 & 0xC0u) == 0x80u) {
                    const uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) |
                                        ((uint32_t)(b1 & 0x3Fu) << 12) |
                                        ((uint32_t)(b2 & 0x3Fu) << 6) |
                                        (uint32_t)(b3 & 0x3Fu);
                    if (cp >= 0x10000u && cp <= 0x10FFFFu) {
                        *p = (const char *)(s + 4);
                        return cp;
                    }
                }
            }
        }
        *p = (const char *)(s + 1);
        return 0xFFFDu;
    }
    *p = (const char *)(s + 1);
    return 0xFFFDu;
}

static int cp_advance_str(uint32_t cp, int scale)
{
    if (cp == 0u || is_zero_width_cp(cp)) return 0;
    if (find_color_icon(cp) != NULL) return ICON_W * scale;
    return GLYPH_W * scale;
}

static int cp_advance_bubble(uint32_t cp, int scale)
{
    if (cp == 0u || is_zero_width_cp(cp)) return 0;
    if (find_color_icon(cp) != NULL) return (ICON_W + 2) * scale;
    return (GLYPH_W + 1) * scale;
}

int face_text_measure_str(const char *str, int scale)
{
    if (str == NULL || scale <= 0) return 0;
    if (scale > 4) scale = 4;
    int width = 0;
    const char *p = str;
    for (;;) {
        const uint32_t cp = face_text_next_cp(&p);
        if (cp == 0u) break;
        width += cp_advance_str(cp, scale);
    }
    return width;
}

static int measure_bubble_line(const char *str, int scale)
{
    int width = 0;
    const char *p = str;
    for (;;) {
        const uint32_t cp = face_text_next_cp(&p);
        if (cp == 0u) break;
        width += cp_advance_bubble(cp, scale);
    }
    return width;
}

static inline uint16_t pack_rgb565(int r, int g, int b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t rgb24_to_565(uint32_t rgb)
{
    return pack_rgb565((int)((rgb >> 16) & 0xFFu),
                       (int)((rgb >> 8) & 0xFFu),
                       (int)(rgb & 0xFFu));
}

static inline uint16_t blend_pixel(uint16_t dst, uint16_t src, int alpha)
{
    if (alpha <= 0) return dst;
    if (alpha >= 255) return src;
    /* Fast 32-bit SWAR RGB565 blend (6-bit alpha 0..64): zero divisions,
     * zero channel bleed (31*64+32 = 2016 < 2048 = bit 11), <= 1 LSB error. */
    const uint32_t a = (uint32_t)((alpha + 2) >> 2);
    const uint32_t inv = 64u - a;
    const uint32_t rb = (((uint32_t)(dst & 0xF81Fu) * inv +
                          (uint32_t)(src & 0xF81Fu) * a + 0x00010020u) >> 6) & 0xF81Fu;
    const uint32_t g  = (((uint32_t)(dst & 0x07E0u) * inv +
                          (uint32_t)(src & 0x07E0u) * a + 0x00000400u) >> 6) & 0x07E0u;
    return (uint16_t)(rb | g);
}

static int clampi(int v, int lo, int hi)
{
    return (v < lo) ? lo : (v > hi ? hi : v);
}

static int str_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

face_text_style_t face_text_style_from_name(const char *name)
{
    if (name == NULL || name[0] == '\0') return FACE_TEXT_BUBBLE;
    if (str_eq_ci(name, "banner") || str_eq_ci(name, "caption")) return FACE_TEXT_BANNER;
    if (str_eq_ci(name, "toast") || str_eq_ci(name, "pill")) return FACE_TEXT_TOAST;
    return FACE_TEXT_BUBBLE;
}

typedef struct {
    char lines[MAX_LINES][MAX_LINE_LEN];
    int line_w[MAX_LINES];
    int count;
    int max_line_w;
    int scale;
    int char_adv;
    int line_h;
    int pad_x;
    int pad_y;
    int radius;
    int pointer_h;
    int box_x0;
    int box_y0;
    int box_x1;
    int box_y1;
    face_rect_t dirty;
} text_layout_t;

static int wrap_lines(const char *text, int max_px, int scale,
                      char lines[MAX_LINES][MAX_LINE_LEN], int line_w[MAX_LINES])
{
    const int min_px = 4 * (GLYPH_W + 1) * scale;
    if (max_px < min_px) max_px = min_px;
    const int ellip_px = 3 * (GLYPH_W + 1) * scale;

    int count = 0;
    const char *p = text;
    while (*p == ' ' || *p == '\t') p++;

    while (*p != '\0' && count < MAX_LINES) {
        const char *scan = p;
        const char *line_end = p;
        const char *last_space = NULL;
        int cur_w = 0;
        bool hit_nl = false;
        bool overflow = false;

        while (*scan != '\0') {
            if (*scan == '\n') {
                hit_nl = true;
                line_end = scan;
                break;
            }
            const char *prev = scan;
            const uint32_t cp = face_text_next_cp(&scan);
            const int adv = cp_advance_bubble(cp, scale);
            if (cur_w + adv > max_px && prev > p) {
                overflow = true;
                line_end = prev;
                break;
            }
            if (cp == ' ' || cp == '\t') {
                last_space = prev;
            }
            cur_w += adv;
            line_end = scan;
        }

        const char *take_end = line_end;
        bool truncated = false;
        if (overflow) {
            if (count == MAX_LINES - 1) {
                truncated = true;
                /* Trim back so "..." fits cleanly on a codepoint boundary. */
                const char *tp = p;
                const char *fit_end = p;
                int tw = 0;
                const int target = (max_px > ellip_px) ? (max_px - ellip_px) : max_px;
                while (tp < line_end) {
                    const char *prev = tp;
                    const uint32_t cp = face_text_next_cp(&tp);
                    const int adv = cp_advance_bubble(cp, scale);
                    if (tw + adv > target) break;
                    tw += adv;
                    fit_end = tp;
                    (void)prev;
                }
                take_end = fit_end;
            } else if (last_space != NULL && last_space > p) {
                take_end = last_space;
            }
        }

        /* Trim trailing ASCII spaces. */
        const char *trim_end = take_end;
        while (trim_end > p && (trim_end[-1] == ' ' || trim_end[-1] == '\t')) {
            trim_end--;
        }

        /* Copy UTF-8 codepoints without splitting multi-byte sequences. */
        size_t w = 0;
        const size_t cap = truncated ? (MAX_LINE_LEN - 4) : (MAX_LINE_LEN - 1);
        const char *cp_it = p;
        while (cp_it < trim_end) {
            const char *before = cp_it;
            (void)face_text_next_cp(&cp_it);
            const size_t blen = (size_t)(cp_it - before);
            if (w + blen > cap) break;
            memcpy(lines[count] + w, before, blen);
            w += blen;
        }
        if (truncated && w + 3 < MAX_LINE_LEN) {
            lines[count][w++] = '.';
            lines[count][w++] = '.';
            lines[count][w++] = '.';
        }
        lines[count][w] = '\0';
        line_w[count] = measure_bubble_line(lines[count], scale);
        count++;
        if (truncated) break;

        p = take_end;
        if (hit_nl && *p == '\n') p++;
        while (*p == ' ' || *p == '\t') p++;
    }
    return count;
}

static bool compute_layout(int screen_w, int screen_h, const char *text,
                           face_text_style_t style, int req_scale, text_layout_t *L)
{
    memset(L, 0, sizeof(*L));
    if (screen_w < 32 || screen_h < 32 || text == NULL || text[0] == '\0') {
        return false;
    }
    int scale = req_scale;
    if (scale <= 0) {
        scale = (screen_w >= 640) ? 2 : 1;
    }
    if (scale > 3) scale = 3;

    L->scale = scale;
    L->char_adv = GLYPH_W * scale + scale;
    L->line_h = GLYPH_H * scale + 3 * scale;
    L->pad_x = (style == FACE_TEXT_TOAST) ? 18 : 24;
    L->pad_y = (style == FACE_TEXT_TOAST) ? 10 : 14;
    L->radius = (style == FACE_TEXT_TOAST) ? 18 : (style == FACE_TEXT_BANNER ? 12 : 20);
    L->pointer_h = (style == FACE_TEXT_BUBBLE) ? 14 : 0;

    int max_box_w = (style == FACE_TEXT_BANNER) ? (screen_w - 32)
                    : (style == FACE_TEXT_TOAST) ? (screen_w - 120)
                    : (screen_w - 96);
    if (max_box_w < 64) max_box_w = screen_w - 8;
    const int max_text_px = max_box_w - 2 * L->pad_x;
    L->count = wrap_lines(text, max_text_px, scale, L->lines, L->line_w);
    if (L->count <= 0) {
        return false;
    }
    L->max_line_w = 0;
    for (int i = 0; i < L->count; i++) {
        if (L->line_w[i] > L->max_line_w) L->max_line_w = L->line_w[i];
    }

    int box_w = (style == FACE_TEXT_BANNER) ? max_box_w : (L->max_line_w + 2 * L->pad_x);
    if (box_w > max_box_w) box_w = max_box_w;
    if (box_w < 60) box_w = 60;
    int text_h = L->count * L->line_h - 3 * scale;
    int box_h = text_h + 2 * L->pad_y;

    L->box_x0 = (screen_w - box_w) / 2;
    L->box_x1 = L->box_x0 + box_w;
    if (style == FACE_TEXT_TOAST) {
        L->box_y0 = 18;
        L->box_y1 = L->box_y0 + box_h;
    } else if (style == FACE_TEXT_BANNER) {
        L->box_y1 = screen_h - 14;
        L->box_y0 = L->box_y1 - box_h;
    } else {
        L->box_y1 = screen_h - 20;
        L->box_y0 = L->box_y1 - box_h;
    }

    L->dirty.x0 = clampi(L->box_x0 - 2, 0, screen_w);
    L->dirty.y0 = clampi(L->box_y0 - L->pointer_h - 2, 0, screen_h);
    L->dirty.x1 = clampi(L->box_x1 + 2, 0, screen_w);
    L->dirty.y1 = clampi(L->box_y1 + 2, 0, screen_h);
    L->dirty.valid = (L->dirty.x1 > L->dirty.x0 && L->dirty.y1 > L->dirty.y0);
    return L->dirty.valid;
}

face_rect_t face_text_measure(int screen_w, int screen_h, const char *text,
                              face_text_style_t style, int scale)
{
    text_layout_t L;
    if (!compute_layout(screen_w, screen_h, text, style, scale, &L)) {
        return (face_rect_t){ 0, 0, 0, 0, false };
    }
    return L.dirty;
}

static bool inside_round_rect(int x, int y, int x0, int y0, int x1, int y1, int r)
{
    if (x < x0 || x >= x1 || y < y0 || y >= y1) return false;
    const int cx = (x < x0 + r) ? (x0 + r) : (x >= x1 - r ? (x1 - r - 1) : x);
    const int cy = (y < y0 + r) ? (y0 + r) : (y >= y1 - r ? (y1 - r - 1) : y);
    const int dx = x - cx;
    const int dy = y - cy;
    return (dx * dx + dy * dy) <= (r * r);
}

/* ---- Smooth corner-rounded AA rasterizer for 8x16 glyphs & 16x16 icons ---- */

static inline int glyph_bit(const uint8_t *rows, int r, int c)
{
    if (r < 0 || r >= GLYPH_H || c < 0 || c >= GLYPH_W) return 0;
    return (rows[r] & (0x80u >> c)) != 0 ? 1 : 0;
}

/* Compute subpixel alpha coverage (0..255) at (sx, sy) inside cell (r, c) for scale >= 2.
 * Preserves sharp vertical/horizontal stems while smoothly rounding diagonal stair-steps. */
static inline int glyph_subpixel_aa(const uint8_t *rows, int r, int c,
                                    int sx, int sy, int scale)
{
    const int self = glyph_bit(rows, r, c);
    if (scale <= 1) {
        return self ? 255 : 0;
    }
    const int u = glyph_bit(rows, r - 1, c);
    const int d = glyph_bit(rows, r + 1, c);
    const int l = glyph_bit(rows, r, c - 1);
    const int ri = glyph_bit(rows, r, c + 1);

    if (self) {
        /* Don't round isolated 1px dots or 1px-thin tips with zero cardinal neighbors. */
        if ((u + d + l + ri) == 0) return 255;
        const bool is_l = (sx == 0);
        const bool is_r = (sx == scale - 1);
        const bool is_t = (sy == 0);
        const bool is_b = (sy == scale - 1);
        const int outer_cov = (scale == 2) ? 136 : 84;
        if (is_t && is_l && !u && !l && !glyph_bit(rows, r - 1, c - 1)) return outer_cov;
        if (is_t && is_r && !u && !ri && !glyph_bit(rows, r - 1, c + 1)) return outer_cov;
        if (is_b && is_l && !d && !l && !glyph_bit(rows, r + 1, c - 1)) return outer_cov;
        if (is_b && is_r && !d && !ri && !glyph_bit(rows, r + 1, c + 1)) return outer_cov;
        if (scale >= 3) {
            if (((sy == 0 && sx == 1) || (sy == 1 && sx == 0)) &&
                !u && !l && !glyph_bit(rows, r - 1, c - 1)) return 212;
            if (((sy == 0 && sx == scale - 2) || (sy == 1 && sx == scale - 1)) &&
                !u && !ri && !glyph_bit(rows, r - 1, c + 1)) return 212;
            if (((sy == scale - 1 && sx == 1) || (sy == scale - 2 && sx == 0)) &&
                !d && !l && !glyph_bit(rows, r + 1, c - 1)) return 212;
            if (((sy == scale - 1 && sx == scale - 2) || (sy == scale - 2 && sx == scale - 1)) &&
                !d && !ri && !glyph_bit(rows, r + 1, c + 1)) return 212;
        }
        return 255;
    }

    /* Empty cell: fill concave diagonal/curve stair-steps with smooth AA bevel. */
    if (l == 0 && ri == 0) return 0;
    const bool is_l = (sx == 0);
    const bool is_r = (sx == scale - 1);
    const bool is_t = (sy == 0);
    const bool is_b = (sy == scale - 1);
    if (is_t && is_l && u && l && !d && !ri) {
        return !glyph_bit(rows, r - 1, c - 1) ? 176 : 118;
    }
    if (is_t && is_r && u && ri && !d && !l) {
        return !glyph_bit(rows, r - 1, c + 1) ? 176 : 118;
    }
    if (is_b && is_l && d && l && !u && !ri) {
        return !glyph_bit(rows, r + 1, c - 1) ? 176 : 118;
    }
    if (is_b && is_r && d && ri && !u && !l) {
        return !glyph_bit(rows, r + 1, c + 1) ? 176 : 118;
    }
    if (scale >= 3) {
        if (((sy == 0 && sx == 1) || (sy == 1 && sx == 0)) && u && l && !d && !ri) {
            return !glyph_bit(rows, r - 1, c - 1) ? 64 : 40;
        }
        if (((sy == 0 && sx == scale - 2) || (sy == 1 && sx == scale - 1)) && u && ri && !d && !l) {
            return !glyph_bit(rows, r - 1, c + 1) ? 64 : 40;
        }
        if (((sy == scale - 1 && sx == 1) || (sy == scale - 2 && sx == 0)) && d && l && !u && !ri) {
            return !glyph_bit(rows, r + 1, c - 1) ? 64 : 40;
        }
        if (((sy == scale - 1 && sx == scale - 2) || (sy == scale - 2 && sx == scale - 1)) && d && ri && !u && !l) {
            return !glyph_bit(rows, r + 1, c + 1) ? 64 : 40;
        }
    }
    return 0;
}

static inline char icon_cell(const color_icon_t *ic, int r, int c)
{
    if (r < 0 || r >= ICON_H || c < 0 || c >= ICON_W) return '.';
    return ic->rows[r][c];
}

static void draw_glyph_rows_fb(uint16_t *fb, int screen_w, int screen_h,
                               int gx, int gy, const uint8_t *rows, int scale,
                               uint16_t col, int alpha)
{
    if (rows == NULL || alpha <= 0) return;
    if (scale == 1) {
        for (int r = 0; r < GLYPH_H; r++) {
            const uint8_t bits = rows[r];
            if (bits == 0) continue;
            const int py = gy + r;
            if (py < 0 || py >= screen_h) continue;
            uint16_t *row = fb + (size_t)py * (size_t)screen_w;
            for (int c = 0; c < GLYPH_W; c++) {
                if ((bits & (0x80u >> c)) == 0) continue;
                const int px = gx + c;
                if (px < 0 || px >= screen_w) continue;
                row[px] = (alpha >= 255) ? col : blend_pixel(row[px], col, alpha);
            }
        }
        return;
    }

    for (int r = 0; r < GLYPH_H; r++) {
        if (rows[r] == 0) continue;
        for (int c = 0; c < GLYPH_W; c++) {
            const int self = glyph_bit(rows, r, c);
            if (!self && !glyph_bit(rows, r, c - 1) && !glyph_bit(rows, r, c + 1)) {
                continue;
            }
            const int py0 = gy + r * scale;
            const int px0 = gx + c * scale;
            for (int sy = 0; sy < scale; sy++) {
                const int py = py0 + sy;
                if (py < 0 || py >= screen_h) continue;
                uint16_t *row = fb + (size_t)py * (size_t)screen_w;
                for (int sx = 0; sx < scale; sx++) {
                    const int px = px0 + sx;
                    if (px < 0 || px >= screen_w) continue;
                    const int cov = glyph_subpixel_aa(rows, r, c, sx, sy, scale);
                    if (cov <= 0) continue;
                    const int eff = (cov == 255) ? alpha : ((cov * alpha + 127) / 255);
                    if (eff <= 0) continue;
                    row[px] = (eff >= 255) ? col : blend_pixel(row[px], col, eff);
                }
            }
        }
    }
}

static void draw_icon_fb(uint16_t *fb, int screen_w, int screen_h,
                         int gx, int gy, const color_icon_t *ic, int scale,
                         int alpha, bool shadow_only, uint16_t shadow_col)
{
    if (ic == NULL || alpha <= 0) return;
    for (int r = 0; r < ICON_H; r++) {
        for (int c = 0; c < ICON_W; c++) {
            const char ch = icon_cell(ic, r, c);
            const bool solid = (ch != '.');
            const char u = icon_cell(ic, r - 1, c);
            const char d = icon_cell(ic, r + 1, c);
            const char l = icon_cell(ic, r, c - 1);
            const char ri = icon_cell(ic, r, c + 1);
            if (!solid && (scale <= 1 || (l == '.' && ri == '.'))) continue;

            const int py0 = gy + r * scale;
            const int px0 = gx + c * scale;
            for (int sy = 0; sy < scale; sy++) {
                const int py = py0 + sy;
                if (py < 0 || py >= screen_h) continue;
                uint16_t *row = fb + (size_t)py * (size_t)screen_w;
                for (int sx = 0; sx < scale; sx++) {
                    const int px = px0 + sx;
                    if (px < 0 || px >= screen_w) continue;
                    char use_ch = ch;
                    int cov = solid ? 255 : 0;
                    if (scale >= 2) {
                        const bool is_l = (sx == 0);
                        const bool is_r = (sx == scale - 1);
                        const bool is_t = (sy == 0);
                        const bool is_b = (sy == scale - 1);
                        if (solid) {
                            const int nc = (u != '.') + (d != '.') + (l != '.') + (ri != '.');
                            if (nc > 0) {
                                if (is_t && is_l && u == '.' && l == '.' && icon_cell(ic, r - 1, c - 1) == '.') cov = 148;
                                else if (is_t && is_r && u == '.' && ri == '.' && icon_cell(ic, r - 1, c + 1) == '.') cov = 148;
                                else if (is_b && is_l && d == '.' && l == '.' && icon_cell(ic, r + 1, c - 1) == '.') cov = 148;
                                else if (is_b && is_r && d == '.' && ri == '.' && icon_cell(ic, r + 1, c + 1) == '.') cov = 148;
                            }
                        } else {
                            if (is_t && is_l && u != '.' && l != '.' && d == '.' && ri == '.') { use_ch = u; cov = 152; }
                            else if (is_t && is_r && u != '.' && ri != '.' && d == '.' && l == '.') { use_ch = u; cov = 152; }
                            else if (is_b && is_l && d != '.' && l != '.' && u == '.' && ri == '.') { use_ch = d; cov = 152; }
                            else if (is_b && is_r && d != '.' && ri != '.' && u == '.' && l == '.') { use_ch = d; cov = 152; }
                        }
                    }
                    if (cov <= 0 || use_ch == '.') continue;
                    const int eff = (cov == 255) ? alpha : ((cov * alpha + 127) / 255);
                    if (eff <= 0) continue;
                    const uint16_t col = shadow_only ? shadow_col : rgb24_to_565(icon_palette_rgb(use_ch));
                    row[px] = (eff >= 255) ? col : blend_pixel(row[px], col, eff);
                }
            }
        }
    }
}

static void draw_line_bubble_fb(uint16_t *fb, int screen_w, int screen_h,
                                int start_x, int start_y, const char *line, int scale,
                                uint16_t fg_col, uint16_t sh_col, int alpha)
{
    int gx = start_x;
    const char *p = line;
    for (;;) {
        const uint32_t cp = face_text_next_cp(&p);
        if (cp == 0u) break;
        if (is_zero_width_cp(cp)) continue;
        const color_icon_t *ic = find_color_icon(cp);
        if (ic != NULL) {
            draw_icon_fb(fb, screen_w, screen_h, gx + 1, start_y + 1, ic, scale, (alpha * 140) / 255, true, sh_col);
            draw_icon_fb(fb, screen_w, screen_h, gx, start_y, ic, scale, alpha, false, sh_col);
        } else {
            const uint8_t *rows = find_glyph_rows(cp);
            draw_glyph_rows_fb(fb, screen_w, screen_h, gx + 1, start_y + 1, rows, scale, sh_col, alpha);
            draw_glyph_rows_fb(fb, screen_w, screen_h, gx, start_y, rows, scale, fg_col, alpha);
        }
        gx += cp_advance_bubble(cp, scale);
    }
}

face_rect_t face_text_draw_themed(uint16_t *fb, int screen_w, int screen_h, const char *text,
                                  face_text_style_t style, uint8_t alpha,
                                  uint32_t bg_rgb, uint32_t border_rgb, uint32_t fg_rgb)
{
    text_layout_t L;
    if (fb == NULL || alpha == 0 || !compute_layout(screen_w, screen_h, text, style, 0, &L)) {
        return (face_rect_t){ 0, 0, 0, 0, false };
    }

    const uint16_t bg_col = rgb24_to_565(bg_rgb);
    const uint16_t bd_col = rgb24_to_565(border_rgb);
    const uint16_t fg_col = rgb24_to_565(fg_rgb);
    const uint16_t sh_col = pack_rgb565(8, 10, 16);

    const int bg_alpha = (218 * alpha) / 255;
    const int bd_alpha = (230 * alpha) / 255;

    /* 1. Rounded translucent background card + 2px subtle border. */
    const int r = L.radius;
    for (int y = L.box_y0; y < L.box_y1; y++) {
        if (y < 0 || y >= screen_h) continue;
        uint16_t *row = fb + (size_t)y * (size_t)screen_w;
        for (int x = L.box_x0; x < L.box_x1; x++) {
            if (x < 0 || x >= screen_w) continue;
            if (!inside_round_rect(x, y, L.box_x0, L.box_y0, L.box_x1, L.box_y1, r)) continue;
            const bool is_border = !inside_round_rect(x, y, L.box_x0 + 2, L.box_y0 + 2,
                                                      L.box_x1 - 2, L.box_y1 - 2,
                                                      (r > 2) ? r - 2 : 0);
            row[x] = blend_pixel(row[x], is_border ? bd_col : bg_col, is_border ? bd_alpha : bg_alpha);
        }
    }

    /* 2. Small upward speech pointer triangle for FACE_TEXT_BUBBLE. */
    if (L.pointer_h > 0) {
        const int mid_x = screen_w / 2;
        for (int dy = 0; dy < L.pointer_h; dy++) {
            const int py = L.box_y0 - L.pointer_h + dy;
            if (py < 0 || py >= screen_h) continue;
            const int half_w = dy;
            uint16_t *row = fb + (size_t)py * (size_t)screen_w;
            for (int px = mid_x - half_w; px <= mid_x + half_w; px++) {
                if (px < 0 || px >= screen_w) continue;
                const bool edge = (px <= mid_x - half_w + 1 || px >= mid_x + half_w - 1);
                row[px] = blend_pixel(row[px], edge ? bd_col : bg_col, edge ? bd_alpha : bg_alpha);
            }
        }
    }

    /* 3. Centered wrapped UTF-8 text lines with inline icons & 1px drop shadow. */
    for (int i = 0; i < L.count; i++) {
        const int start_x = L.box_x0 + ((L.box_x1 - L.box_x0) - L.line_w[i]) / 2;
        const int start_y = L.box_y0 + L.pad_y + i * L.line_h;
        draw_line_bubble_fb(fb, screen_w, screen_h, start_x, start_y, L.lines[i], L.scale,
                            fg_col, sh_col, alpha);
    }

    return L.dirty;
}

face_rect_t face_text_draw(uint16_t *fb, int screen_w, int screen_h, const char *text,
                           face_text_style_t style, uint8_t alpha)
{
    return face_text_draw_themed(fb, screen_w, screen_h, text, style, alpha,
                                 0x121724u, 0x6078A0u, 0xF8FAFCu);
}

/* ---- cached speech-bubble sprite ---- */

static void sprite_put(uint16_t *rgb, uint8_t *alpha, int w, int h,
                       int px, int py, uint16_t col, int a)
{
    if (px < 0 || px >= w || py < 0 || py >= h || a <= 0) return;
    if (a > 255) a = 255;
    const size_t idx = (size_t)py * (size_t)w + (size_t)px;
    const int da = alpha[idx];
    if (da == 0 || a == 255) {
        rgb[idx] = col;
        alpha[idx] = (uint8_t)a;
        return;
    }
    /* Porter-Duff source-over blend into sprite buffer. */
    const int inv = 255 - a;
    const int out_a = a + (da * inv + 127) / 255;
    if (out_a <= 0) return;
    const int dr = ((rgb[idx] >> 11) & 0x1F);
    const int dg = ((rgb[idx] >> 5) & 0x3F);
    const int db = (rgb[idx] & 0x1F);
    const int sr = ((col >> 11) & 0x1F);
    const int sg = ((col >> 5) & 0x3F);
    const int sb = (col & 0x1F);
    const int num_r = sr * a * 255 + dr * da * inv;
    const int num_g = sg * a * 255 + dg * da * inv;
    const int num_b = sb * a * 255 + db * da * inv;
    const int den = out_a * 255;
    rgb[idx] = (uint16_t)(((num_r / den) << 11) | ((num_g / den) << 5) | (num_b / den));
    alpha[idx] = (uint8_t)(out_a > 255 ? 255 : out_a);
}

static void sprite_draw_glyph_rows(uint16_t *rgb, uint8_t *alpha, int w, int h,
                                   int gx, int gy, const uint8_t *rows, int scale,
                                   uint16_t col, int a)
{
    if (rows == NULL || a <= 0) return;
    for (int r = 0; r < GLYPH_H; r++) {
        if (rows[r] == 0) continue;
        for (int c = 0; c < GLYPH_W; c++) {
            const int self = glyph_bit(rows, r, c);
            if (!self && (scale <= 1 || (!glyph_bit(rows, r, c - 1) && !glyph_bit(rows, r, c + 1)))) {
                continue;
            }
            const int py0 = gy + r * scale;
            const int px0 = gx + c * scale;
            for (int sy = 0; sy < scale; sy++) {
                for (int sx = 0; sx < scale; sx++) {
                    const int cov = glyph_subpixel_aa(rows, r, c, sx, sy, scale);
                    if (cov <= 0) continue;
                    const int eff = (cov == 255) ? a : ((cov * a + 127) / 255);
                    if (eff > 0) sprite_put(rgb, alpha, w, h, px0 + sx, py0 + sy, col, eff);
                }
            }
        }
    }
}

static void sprite_draw_icon(uint16_t *rgb, uint8_t *alpha, int w, int h,
                             int gx, int gy, const color_icon_t *ic, int scale,
                             int a, bool shadow_only, uint16_t shadow_col)
{
    if (ic == NULL || a <= 0) return;
    for (int r = 0; r < ICON_H; r++) {
        for (int c = 0; c < ICON_W; c++) {
            const char ch = icon_cell(ic, r, c);
            const bool solid = (ch != '.');
            const char u = icon_cell(ic, r - 1, c);
            const char d = icon_cell(ic, r + 1, c);
            const char l = icon_cell(ic, r, c - 1);
            const char ri = icon_cell(ic, r, c + 1);
            if (!solid && (scale <= 1 || (l == '.' && ri == '.'))) continue;

            const int py0 = gy + r * scale;
            const int px0 = gx + c * scale;
            for (int sy = 0; sy < scale; sy++) {
                for (int sx = 0; sx < scale; sx++) {
                    char use_ch = ch;
                    int cov = solid ? 255 : 0;
                    if (scale >= 2) {
                        const bool is_l = (sx == 0);
                        const bool is_r = (sx == scale - 1);
                        const bool is_t = (sy == 0);
                        const bool is_b = (sy == scale - 1);
                        if (solid) {
                            const int nc = (u != '.') + (d != '.') + (l != '.') + (ri != '.');
                            if (nc > 0) {
                                if (is_t && is_l && u == '.' && l == '.' && icon_cell(ic, r - 1, c - 1) == '.') cov = 148;
                                else if (is_t && is_r && u == '.' && ri == '.' && icon_cell(ic, r - 1, c + 1) == '.') cov = 148;
                                else if (is_b && is_l && d == '.' && l == '.' && icon_cell(ic, r + 1, c - 1) == '.') cov = 148;
                                else if (is_b && is_r && d == '.' && ri == '.' && icon_cell(ic, r + 1, c + 1) == '.') cov = 148;
                            }
                        } else {
                            if (is_t && is_l && u != '.' && l != '.' && d == '.' && ri == '.') { use_ch = u; cov = 152; }
                            else if (is_t && is_r && u != '.' && ri != '.' && d == '.' && l == '.') { use_ch = u; cov = 152; }
                            else if (is_b && is_l && d != '.' && l != '.' && u == '.' && ri == '.') { use_ch = d; cov = 152; }
                            else if (is_b && is_r && d != '.' && ri != '.' && u == '.' && l == '.') { use_ch = d; cov = 152; }
                        }
                    }
                    if (cov <= 0 || use_ch == '.') continue;
                    const int eff = (cov == 255) ? a : ((cov * a + 127) / 255);
                    if (eff <= 0) continue;
                    const uint16_t col = shadow_only ? shadow_col : rgb24_to_565(icon_palette_rgb(use_ch));
                    sprite_put(rgb, alpha, w, h, px0 + sx, py0 + sy, col, eff);
                }
            }
        }
    }
}

void face_text_sprite_init(face_text_sprite_t *sp)
{
    if (sp == NULL) return;
    memset(sp, 0, sizeof(*sp));
}

void face_text_sprite_free(face_text_sprite_t *sp)
{
    if (sp == NULL) return;
    void (*ff)(void *) = sp->free_fn ? sp->free_fn : free;
    if (sp->rgb != NULL) ff(sp->rgb);
    if (sp->alpha != NULL) ff(sp->alpha);
    memset(sp, 0, sizeof(*sp));
}

bool face_text_sprite_prepare(face_text_sprite_t *sp, int screen_w, int screen_h,
                              const char *text, face_text_style_t style,
                              uint32_t bg_rgb, uint32_t border_rgb, uint32_t fg_rgb,
                              void *(*alloc_fn)(size_t), void (*free_fn)(void *))
{
    if (sp == NULL || text == NULL || text[0] == '\0') {
        return false;
    }
    if (sp->valid && sp->screen_w == screen_w && sp->screen_h == screen_h &&
        sp->style == style && sp->bg_rgb == bg_rgb && sp->border_rgb == border_rgb &&
        sp->fg_rgb == fg_rgb && strcmp(sp->text, text) == 0) {
        return true; /* cache hit */
    }

    face_text_sprite_free(sp);
    text_layout_t L;
    if (!compute_layout(screen_w, screen_h, text, style, 0, &L)) {
        return false;
    }

    void *(*af)(size_t) = alloc_fn ? alloc_fn : malloc;
    void (*ff)(void *) = free_fn ? free_fn : free;
    const int sw = L.dirty.x1 - L.dirty.x0;
    const int sh = L.dirty.y1 - L.dirty.y0;
    const size_t px_count = (size_t)sw * (size_t)sh;
    uint16_t *rgb = af(px_count * sizeof(uint16_t));
    uint8_t *alpha = af(px_count);
    if (rgb == NULL || alpha == NULL) {
        if (rgb) ff(rgb);
        if (alpha) ff(alpha);
        return false;
    }
    memset(rgb, 0, px_count * sizeof(uint16_t));
    memset(alpha, 0, px_count);

    const uint16_t bg_col = rgb24_to_565(bg_rgb);
    const uint16_t bd_col = rgb24_to_565(border_rgb);
    const uint16_t fg_col = rgb24_to_565(fg_rgb);
    const uint16_t sh_col = pack_rgb565(8, 10, 16);

    const int ox = L.dirty.x0;
    const int oy = L.dirty.y0;
    const int r = L.radius;

    /* 1. Card + 2px border */
    for (int y = L.box_y0; y < L.box_y1; y++) {
        for (int x = L.box_x0; x < L.box_x1; x++) {
            if (!inside_round_rect(x, y, L.box_x0, L.box_y0, L.box_x1, L.box_y1, r)) continue;
            const bool is_border = !inside_round_rect(x, y, L.box_x0 + 2, L.box_y0 + 2,
                                                      L.box_x1 - 2, L.box_y1 - 2,
                                                      (r > 2) ? r - 2 : 0);
            sprite_put(rgb, alpha, sw, sh, x - ox, y - oy,
                       is_border ? bd_col : bg_col, is_border ? 230 : 218);
        }
    }

    /* 2. Pointer triangle for FACE_TEXT_BUBBLE */
    if (L.pointer_h > 0) {
        const int mid_x = screen_w / 2;
        for (int dy = 0; dy < L.pointer_h; dy++) {
            const int py = L.box_y0 - L.pointer_h + dy;
            const int half_w = dy;
            for (int px = mid_x - half_w; px <= mid_x + half_w; px++) {
                const bool edge = (px <= mid_x - half_w + 1 || px >= mid_x + half_w - 1);
                sprite_put(rgb, alpha, sw, sh, px - ox, py - oy,
                           edge ? bd_col : bg_col, edge ? 230 : 218);
            }
        }
    }

    /* 3. Centered wrapped UTF-8 glyphs & inline icons with 1px drop shadow */
    for (int i = 0; i < L.count; i++) {
        int gx = L.box_x0 + ((L.box_x1 - L.box_x0) - L.line_w[i]) / 2 - ox;
        const int gy = L.box_y0 + L.pad_y + i * L.line_h - oy;
        const char *p = L.lines[i];
        for (;;) {
            const uint32_t cp = face_text_next_cp(&p);
            if (cp == 0u) break;
            if (is_zero_width_cp(cp)) continue;
            const color_icon_t *ic = find_color_icon(cp);
            if (ic != NULL) {
                sprite_draw_icon(rgb, alpha, sw, sh, gx + 1, gy + 1, ic, L.scale, 140, true, sh_col);
                sprite_draw_icon(rgb, alpha, sw, sh, gx, gy, ic, L.scale, 255, false, sh_col);
            } else {
                const uint8_t *rows = find_glyph_rows(cp);
                sprite_draw_glyph_rows(rgb, alpha, sw, sh, gx + 1, gy + 1, rows, L.scale, sh_col, 255);
                sprite_draw_glyph_rows(rgb, alpha, sw, sh, gx, gy, rows, L.scale, fg_col, 255);
            }
            gx += cp_advance_bubble(cp, L.scale);
        }
    }

    sp->x0 = ox;
    sp->y0 = oy;
    sp->w = sw;
    sp->h = sh;
    sp->rgb = rgb;
    sp->alpha = alpha;
    snprintf(sp->text, sizeof(sp->text), "%s", text);
    sp->style = style;
    sp->bg_rgb = bg_rgb;
    sp->border_rgb = border_rgb;
    sp->fg_rgb = fg_rgb;
    sp->screen_w = screen_w;
    sp->screen_h = screen_h;
    sp->free_fn = ff;
    sp->valid = true;
    return true;
}

static void blit_sprite_row_swar(uint16_t *dst, const uint16_t *srgb, const uint8_t *sa,
                                 int count, int global_alpha)
{
    int i = 0;
    if (global_alpha >= 255) {
        while (i < count) {
            const uint8_t a0 = sa[i];
            if (a0 == 0u) {
                i++;
                while (i + 4 <= count && (((uintptr_t)(sa + i) & 3u) != 0u) && sa[i] == 0u) i++;
                while (i + 4 <= count) {
                    uint32_t w;
                    memcpy(&w, sa + i, 4);
                    if (w != 0u) break;
                    i += 4;
                }
                while (i < count && sa[i] == 0u) i++;
                continue;
            }
            if (a0 == 255u) {
                const int start = i;
                i++;
                while (i + 4 <= count && (((uintptr_t)(sa + i) & 3u) != 0u) && sa[i] == 255u) i++;
                while (i + 4 <= count) {
                    uint32_t w;
                    memcpy(&w, sa + i, 4);
                    if (w != 0xFFFFFFFFu) break;
                    i += 4;
                }
                while (i < count && sa[i] == 255u) i++;
                memcpy(dst + start, srgb + start, (size_t)(i - start) * sizeof(uint16_t));
                continue;
            }
            const uint32_t a6 = (uint32_t)((a0 + 2u) >> 2);
            const uint32_t inv6 = 64u - a6;
            do {
                const uint16_t d = dst[i];
                const uint16_t s = srgb[i];
                const uint32_t rb = (((uint32_t)(d & 0xF81Fu) * inv6 +
                                      (uint32_t)(s & 0xF81Fu) * a6 + 0x00010020u) >> 6) & 0xF81Fu;
                const uint32_t g  = (((uint32_t)(d & 0x07E0u) * inv6 +
                                      (uint32_t)(s & 0x07E0u) * a6 + 0x00000400u) >> 6) & 0x07E0u;
                dst[i] = (uint16_t)(rb | g);
                i++;
            } while (i < count && sa[i] == a0);
        }
    } else {
        while (i < count) {
            const uint8_t a0 = sa[i];
            if (a0 == 0u) {
                i++;
                while (i + 4 <= count && (((uintptr_t)(sa + i) & 3u) != 0u) && sa[i] == 0u) i++;
                while (i + 4 <= count) {
                    uint32_t w;
                    memcpy(&w, sa + i, 4);
                    if (w != 0u) break;
                    i += 4;
                }
                while (i < count && sa[i] == 0u) i++;
                continue;
            }
            const int v = (int)a0 * global_alpha;
            const int eff = (v + 1 + (v >> 8)) >> 8; /* exact v / 255 */
            if (eff <= 0) {
                do { i++; } while (i < count && sa[i] == a0);
                continue;
            }
            const uint32_t a6 = (uint32_t)((eff + 2) >> 2);
            const uint32_t inv6 = 64u - a6;
            do {
                const uint16_t d = dst[i];
                const uint16_t s = srgb[i];
                const uint32_t rb = (((uint32_t)(d & 0xF81Fu) * inv6 +
                                      (uint32_t)(s & 0xF81Fu) * a6 + 0x00010020u) >> 6) & 0xF81Fu;
                const uint32_t g  = (((uint32_t)(d & 0x07E0u) * inv6 +
                                      (uint32_t)(s & 0x07E0u) * a6 + 0x00000400u) >> 6) & 0x07E0u;
                dst[i] = (uint16_t)(rb | g);
                i++;
            } while (i < count && sa[i] == a0);
        }
    }
}

face_rect_t face_text_sprite_blit(uint16_t *fb, int screen_w, int screen_h,
                                  const face_text_sprite_t *sp, uint8_t global_alpha)
{
    if (fb == NULL || sp == NULL || !sp->valid || sp->rgb == NULL || sp->alpha == NULL ||
        global_alpha == 0) {
        return (face_rect_t){ 0, 0, 0, 0, false };
    }
    const int x0 = clampi(sp->x0, 0, screen_w);
    const int y0 = clampi(sp->y0, 0, screen_h);
    const int x1 = clampi(sp->x0 + sp->w, 0, screen_w);
    const int y1 = clampi(sp->y0 + sp->h, 0, screen_h);
    if (x1 <= x0 || y1 <= y0) {
        return (face_rect_t){ 0, 0, 0, 0, false };
    }

    const int count = x1 - x0;
    const int sx_off = x0 - sp->x0;
    for (int y = y0; y < y1; y++) {
        const int sy = y - sp->y0;
        const uint16_t *srgb = sp->rgb + (size_t)sy * (size_t)sp->w + (size_t)sx_off;
        const uint8_t *sa = sp->alpha + (size_t)sy * (size_t)sp->w + (size_t)sx_off;
        uint16_t *dst = fb + (size_t)y * (size_t)screen_w + x0;
        blit_sprite_row_swar(dst, srgb, sa, count, (int)global_alpha);
    }
    return (face_rect_t){ x0, y0, x1, y1, true };
}

void face_text_draw_str(uint16_t *fb, int screen_w, int screen_h,
                        int x, int y, const char *str, int scale,
                        uint32_t fg_rgb, uint8_t alpha)
{
    if (fb == NULL || str == NULL || alpha == 0 || scale <= 0) {
        return;
    }
    if (scale > 4) scale = 4;
    const uint16_t col = rgb24_to_565(fg_rgb);
    const uint16_t sh_col = pack_rgb565(8, 10, 16);
    int cx = x;
    const char *p = str;
    for (;;) {
        const uint32_t cp = face_text_next_cp(&p);
        if (cp == 0u) break;
        if (is_zero_width_cp(cp)) continue;
        if (cx >= screen_w) break;
        const int adv = cp_advance_str(cp, scale);
        if (cx + adv > 0) {
            const color_icon_t *ic = find_color_icon(cp);
            if (ic != NULL) {
                draw_icon_fb(fb, screen_w, screen_h, cx, y, ic, scale, alpha, false, sh_col);
            } else {
                const uint8_t *rows = find_glyph_rows(cp);
                draw_glyph_rows_fb(fb, screen_w, screen_h, cx, y, rows, scale, col, alpha);
            }
        }
        cx += adv;
    }
}
