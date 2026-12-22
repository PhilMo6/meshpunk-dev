/**
 * @file lv_label_private.h
 *
 */

#ifndef LV_LABEL_PRIVATE_H
#define LV_LABEL_PRIVATE_H

#ifdef __cplusplus
extern "C" {
#endif

/*********************
 *      INCLUDES
 *********************/

#include "../../draw/lv_draw_label_private.h"
#include "../../core/lv_obj_private.h"
#include "lv_label.h"

#if LV_USE_LABEL != 0

/*********************
 *      DEFINES
 *********************/

/**********************
 *      TYPEDEFS
 **********************/

struct lv_label_t {
    lv_obj_t obj;
    char * text;
    union {
        char * tmp_ptr; /**< Pointer to the allocated memory containing the character replaced by dots */
        char tmp[LV_LABEL_DOT_NUM + 1]; /**< Directly store the characters if <=4 characters */
    } dot;
    uint32_t dot_end;  /**< The real text length, used in dot mode */

#if LV_LABEL_LONG_TXT_HINT
    lv_draw_label_hint_t hint;
#endif

#if LV_LABEL_TEXT_SELECTION
    uint32_t sel_start;
    uint32_t sel_end;
#endif

    lv_point_t size_cache;              /**< Text size cache */
    lv_point_t offset;                  /**< Text draw position offset */
    lv_label_long_mode_t long_mode : 3; /**< Determine what to do with the long texts */
    uint8_t static_txt : 1;             /**< Flag to indicate the text is static */
    uint8_t expand : 1;                 /**< Ignore real width (used by the library with LV_LABEL_LONG_SCROLL) */
    uint8_t dot_tmp_alloc : 1;          /**< 1: dot is allocated, 0: dot directly holds up to 4 chars */
    uint8_t invalid_size_cache : 1;     /**< 1: Recalculate size and update cache */
    /* MESHPUNK: horizontal scroll (lv_label.c) */
    uint8_t scroll_over : 1;            /**< 1: the text is wider than the label's content box */
    uint8_t scroll_once : 1;            /**< 1: LV_LABEL_LONG_SCROLL_ONCE owes this text its pass, or the pass runs */
    uint8_t scroll_one_line : 1;        /**< 1: the text has no line break */
    uint8_t scroll_ext_top;             /**< One-line text: pixels its letters reach above the font's line */
    uint8_t scroll_ext_bottom;          /**< One-line text: pixels its letters reach below the font's line */
    uint16_t scroll_skip_i;             /**< Moving text: byte index of the first letter that is drawn */
    uint16_t scroll_skip_w;             /**< Moving text: width of the letters before `scroll_skip_i` */
    uint16_t scroll_rest_w;             /**< At offset 0 the text is drawn this wide and dots follow. 0: drawn in full */
    uint16_t scroll_text_hash;          /**< Hash of the text LV_LABEL_LONG_SCROLL_ONCE last saw */
    int32_t scroll_dist;                /**< Circular modes: text width + gap, the distance of one pass. 0: no scroll */
};


/**********************
 * GLOBAL PROTOTYPES
 **********************/

/**********************
 *      MACROS
 **********************/

#endif /* LV_USE_LABEL != 0 */

#ifdef __cplusplus
} /*extern "C"*/
#endif

#endif /*LV_LABEL_PRIVATE_H*/
