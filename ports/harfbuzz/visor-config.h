// Lo que HB_LEAN deja y aquí no se usa.
#define HB_OPTIMIZE_SIZE
#define HB_OPTIMIZE_SIZE_MORE
#define HB_NO_AAT
#define HB_NO_BEYOND_64K
#define HB_NO_CUBIC_GLYF
#define HB_NO_SVG
#define HB_NO_UCD_UNASSIGNED
// HB_LEAN también quita esto, y es con lo que se dibujan las letras y los emojis en color.
#undef HB_NO_COLOR
#undef HB_NO_DRAW
#undef HB_NO_PAINT
// Las fuentes variables, que tienen todos los grosores en un archivo.
#undef HB_NO_VAR
