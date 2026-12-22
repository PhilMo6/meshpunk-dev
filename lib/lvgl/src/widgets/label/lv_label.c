/**
 * @file lv_label.c
 *
 */

/*********************
 *      INCLUDES
 *********************/
#include "lv_label_private.h"
#include "../../misc/lv_area_private.h"
#include "../../misc/lv_anim_private.h"
#include "../../draw/lv_draw_label_private.h"
#include "../../core/lv_obj_class_private.h"
#if LV_USE_LABEL != 0
#include "../../core/lv_obj_private.h"
#include "../../misc/lv_assert.h"
#include "../../core/lv_group.h"
#include "../../display/lv_display.h"
#include "../../draw/lv_draw_private.h"
#include "../../misc/lv_color.h"
#include "../../misc/lv_math.h"
#include "../../misc/lv_bidi_private.h"
#include "../../misc/lv_text_ap.h"
#include "../../misc/lv_text_private.h"
#include "../../stdlib/lv_sprintf.h"
#include "../../stdlib/lv_string.h"
#include "../../others/gridnav/lv_gridnav.h" /* MESHPUNK: lv_gridnav_is_container() */
#include "../../core/lv_obj_draw_private.h" /* MESHPUNK: lv_obj_get_ext_draw_size() */

/*********************
 *      DEFINES
 *********************/
#define MY_CLASS (&lv_label_class)

#define LV_LABEL_DEF_SCROLL_SPEED   lv_anim_speed_clamped(40, 300, 10000)
#define LV_LABEL_SCROLL_DELAY       300
#define LV_LABEL_DOT_END_INV 0xFFFFFFFF
#define LV_LABEL_HINT_HEIGHT_LIMIT 1024 /*Enable "hint" to buffer info about labels larger than this. (Speed up drawing)*/

/* MESHPUNK: horizontal scroll. Speed in pixels a second for a text of any length, and the rest
 * at the start of each pass (and at both ends in LV_LABEL_LONG_SCROLL) in ms. Vertical scroll
 * keeps LV_LABEL_DEF_SCROLL_SPEED and LV_LABEL_SCROLL_DELAY. */
#ifndef LV_LABEL_SCROLL_SPEED
    #define LV_LABEL_SCROLL_SPEED 40
#endif
#ifndef LV_LABEL_SCROLL_PAUSE
    #define LV_LABEL_SCROLL_PAUSE 1500
#endif
#if LV_USE_BIDI
    #error "MESHPUNK: the horizontal label scroll is written for left-to-right text only"
#endif

/* MESHPUNK: the long modes that roll the text circularly, and all that scroll it */
#define LONG_MODE_IS_CIRCULAR(m) ((m) == LV_LABEL_LONG_SCROLL_CIRCULAR || (m) == LV_LABEL_LONG_SCROLL_ONCE || \
                                  (m) == LV_LABEL_LONG_SCROLL_FOCUS)
#define LONG_MODE_IS_SCROLL(m)   ((m) == LV_LABEL_LONG_SCROLL || LONG_MODE_IS_CIRCULAR(m))

/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *  STATIC PROTOTYPES
 **********************/
static void lv_label_constructor(const lv_obj_class_t * class_p, lv_obj_t * obj);
static void lv_label_destructor(const lv_obj_class_t * class_p, lv_obj_t * obj);
static void lv_label_event(const lv_obj_class_t * class_p, lv_event_t * e);
static void draw_main(lv_event_t * e);

static void lv_label_refr_text(lv_obj_t * obj);
static void lv_label_revert_dots(lv_obj_t * label);

static bool lv_label_set_dot_tmp(lv_obj_t * label, char * data, uint32_t len);
static char * lv_label_get_dot_tmp(lv_obj_t * label);
static void lv_label_dot_tmp_free(lv_obj_t * label);
static void set_ofs_x_anim(void * obj, int32_t v);
static void set_ofs_y_anim(void * obj, int32_t v);
/* MESHPUNK: horizontal scroll */
static bool scroll_x_update(lv_obj_t * obj, int32_t text_w, int32_t box_w, const lv_font_t * font,
                            int32_t letter_space);
static uint16_t scroll_rest_width(const char * txt, const lv_font_t * font, int32_t letter_space, int32_t box_w);
static void scroll_skip_update(lv_label_t * label, const lv_font_t * font, int32_t letter_space);
static void scroll_measure_ext(lv_label_t * label, const lv_font_t * font);
static void scroll_line_area(const lv_obj_t * obj, lv_area_t * area);
static uint16_t scroll_text_hash(const char * txt);
static int32_t scroll_path_circular(const lv_anim_t * a);
static int32_t scroll_path_linear(const lv_anim_t * a);
static void scroll_once_done(lv_anim_t * a);
static bool focus_item_focused(lv_obj_t * obj);
static lv_obj_tree_walk_res_t focus_walk_cb(lv_obj_t * obj, void * user_data);
static size_t get_text_length(const char * text);
static void copy_text_to_label(lv_label_t * label, const char * text);
static lv_text_flag_t get_label_flags(lv_label_t * label);
static void calculate_x_coordinate(int32_t * x, const lv_text_align_t align, const char * txt,
                                   uint32_t length, const lv_font_t * font, int32_t letter_space, lv_area_t * txt_coords);

/**********************
 *  STATIC VARIABLES
 **********************/
#if LV_USE_OBJ_PROPERTY
static const lv_property_ops_t properties[] = {
    {
        .id = LV_PROPERTY_LABEL_TEXT,
        .setter = lv_label_set_text,
        .getter = lv_label_get_text,
    },
    {
        .id = LV_PROPERTY_LABEL_LONG_MODE,
        .setter = lv_label_set_long_mode,
        .getter = lv_label_get_long_mode,
    },
    {
        .id = LV_PROPERTY_LABEL_TEXT_SELECTION_START,
        .setter = lv_label_set_text_selection_start,
        .getter = lv_label_get_text_selection_start,
    },
    {
        .id = LV_PROPERTY_LABEL_TEXT_SELECTION_END,
        .setter = lv_label_set_text_selection_end,
        .getter = lv_label_get_text_selection_end,
    },
};
#endif

const lv_obj_class_t lv_label_class = {
    .constructor_cb = lv_label_constructor,
    .destructor_cb = lv_label_destructor,
    .event_cb = lv_label_event,
    .width_def = LV_SIZE_CONTENT,
    .height_def = LV_SIZE_CONTENT,
    .instance_size = sizeof(lv_label_t),
    .base_class = &lv_obj_class,
    .name = "label",
#if LV_USE_OBJ_PROPERTY
    .prop_index_start = LV_PROPERTY_LABEL_START,
    .prop_index_end = LV_PROPERTY_LABEL_END,
    .properties = properties,
    .properties_count = sizeof(properties) / sizeof(properties[0]),

#if LV_USE_OBJ_PROPERTY_NAME
    .property_names = lv_label_property_names,
    .names_count = sizeof(lv_label_property_names) / sizeof(lv_property_name_t),
#endif

#endif
};

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

lv_obj_t * lv_label_create(lv_obj_t * parent)
{
    LV_LOG_INFO("begin");
    lv_obj_t * obj = lv_obj_class_create_obj(MY_CLASS, parent);
    lv_obj_class_init_obj(obj);
    return obj;
}

/*=====================
 * Setter functions
 *====================*/

void lv_label_set_text(lv_obj_t * obj, const char * text)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);
    lv_label_t * label = (lv_label_t *)obj;

    lv_obj_invalidate(obj);

    /*If text is NULL then just refresh with the current text*/
    if(text == NULL) text = label->text;

    const size_t text_len = get_text_length(text);

    /*If set its own text then reallocate it (maybe its size changed)*/
    if(label->text == text && label->static_txt == 0) {
        label->text = lv_realloc(label->text, text_len);
        LV_ASSERT_MALLOC(label->text);
        if(label->text == NULL) return;

#if LV_USE_ARABIC_PERSIAN_CHARS
        lv_text_ap_proc(label->text, label->text);
#endif

    }
    else {
        /*Free the old text*/
        if(label->text != NULL && label->static_txt == 0) {
            lv_free(label->text);
            label->text = NULL;
        }

        label->text = lv_malloc(text_len);
        LV_ASSERT_MALLOC(label->text);
        if(label->text == NULL) return;

        copy_text_to_label(label, text);

        /*Now the text is dynamically allocated*/
        label->static_txt = 0;
    }

    lv_label_refr_text(obj);
}

void lv_label_set_text_fmt(lv_obj_t * obj, const char * fmt, ...)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);
    LV_ASSERT_NULL(fmt);

    lv_obj_invalidate(obj);
    lv_label_t * label = (lv_label_t *)obj;

    /*If text is NULL then refresh*/
    if(fmt == NULL) {
        lv_label_refr_text(obj);
        return;
    }

    if(label->text != NULL && label->static_txt == 0) {
        lv_free(label->text);
        label->text = NULL;
    }

    va_list args;
    va_start(args, fmt);
    label->text = lv_text_set_text_vfmt(fmt, args);
    va_end(args);
    label->static_txt = 0; /*Now the text is dynamically allocated*/

    lv_label_refr_text(obj);
}

void lv_label_set_text_static(lv_obj_t * obj, const char * text)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);
    lv_label_t * label = (lv_label_t *)obj;

    if(label->static_txt == 0 && label->text != NULL) {
        lv_free(label->text);
        label->text = NULL;
    }

    if(text != NULL) {
        label->static_txt = 1;
        label->text       = (char *)text;
    }

    lv_label_refr_text(obj);
}

void lv_label_set_long_mode(lv_obj_t * obj, lv_label_long_mode_t long_mode)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);

    lv_label_t * label = (lv_label_t *)obj;

    /*Delete the old animation (if exists)*/
    lv_anim_delete(obj, set_ofs_x_anim);
    lv_anim_delete(obj, set_ofs_y_anim);
    lv_point_set(&label->offset, 0, 0);

    /* MESHPUNK: the horizontal scroll starts from nothing in the new mode */
    label->scroll_over = 0;
    label->scroll_once = long_mode == LV_LABEL_LONG_SCROLL_ONCE;
    label->scroll_one_line = 0;
    label->scroll_ext_top = 0;
    label->scroll_ext_bottom = 0;
    label->scroll_rest_w = 0;
    label->scroll_skip_i = 0;
    label->scroll_skip_w = 0;
    label->scroll_text_hash = 0;
    label->scroll_dist = 0;

    if(LONG_MODE_IS_SCROLL(long_mode) || long_mode == LV_LABEL_LONG_CLIP)
        label->expand = 1;
    else
        label->expand = 0;

    /*Restore the character under the dots*/
    if(label->long_mode == LV_LABEL_LONG_DOT && label->dot_end != LV_LABEL_DOT_END_INV) {
        lv_label_revert_dots(obj);
    }

    label->long_mode = long_mode;
    lv_label_refr_text(obj);
}

/* MESHPUNK: see the header. */
void lv_label_focus_changed(lv_obj_t * obj)
{
    lv_obj_tree_walk(obj, focus_walk_cb, NULL);
}

void lv_label_set_text_selection_start(lv_obj_t * obj, uint32_t index)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);

#if LV_LABEL_TEXT_SELECTION
    lv_label_t * label = (lv_label_t *)obj;
    label->sel_start   = index;
    lv_obj_invalidate(obj);
#else
    LV_UNUSED(obj);    /*Unused*/
    LV_UNUSED(index);  /*Unused*/
#endif
}

void lv_label_set_text_selection_end(lv_obj_t * obj, uint32_t index)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);

#if LV_LABEL_TEXT_SELECTION
    lv_label_t * label = (lv_label_t *)obj;
    label->sel_end     = index;
    lv_obj_invalidate(obj);
#else
    LV_UNUSED(obj);   /*Unused*/
    LV_UNUSED(index); /*Unused*/
#endif
}

/*=====================
 * Getter functions
 *====================*/

char * lv_label_get_text(const lv_obj_t * obj)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);
    lv_label_t * label = (lv_label_t *)obj;
    return label->text;
}

lv_label_long_mode_t lv_label_get_long_mode(const lv_obj_t * obj)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);
    lv_label_t * label = (lv_label_t *)obj;
    return label->long_mode;
}

void lv_label_get_letter_pos(const lv_obj_t * obj, uint32_t char_id, lv_point_t * pos)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);
    LV_ASSERT_NULL(pos);

    lv_label_t * label = (lv_label_t *)obj;
    const char * txt = lv_label_get_text(obj);
    const lv_text_align_t align = lv_obj_calculate_style_text_align(obj, LV_PART_MAIN, txt);

    if(txt[0] == '\0') {
        pos->y = 0;
        switch(align) {
            case LV_TEXT_ALIGN_LEFT:
                pos->x = 0;
                break;
            case LV_TEXT_ALIGN_RIGHT:
                pos->x = lv_obj_get_content_width(obj);
                break;
            case LV_TEXT_ALIGN_CENTER:
                pos->x = lv_obj_get_content_width(obj) / 2;
                break;
            default:
                break;
        }
        return;
    }

    lv_text_flag_t flag = get_label_flags(label);

    const uint32_t byte_id = lv_text_encoded_get_byte_id(txt, char_id);
    /*Search the line of the index letter*/
    const int32_t line_space = lv_obj_get_style_text_line_space(obj, LV_PART_MAIN);
    const int32_t letter_space = lv_obj_get_style_text_letter_space(obj, LV_PART_MAIN);

    const lv_font_t * font = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
    const int32_t letter_height = lv_font_get_line_height(font);

    lv_area_t txt_coords;
    lv_obj_get_content_coords(obj, &txt_coords);
    const int32_t max_w = lv_area_get_width(&txt_coords);
    const int32_t max_h = lv_area_get_height(&txt_coords);

    int32_t y = 0;
    uint32_t line_start = 0;
    uint32_t new_line_start = 0;
    while(txt[new_line_start] != '\0') {
        bool last_line = y + letter_height + line_space + letter_height > max_h;
        if(last_line && label->long_mode == LV_LABEL_LONG_DOT) flag |= LV_TEXT_FLAG_BREAK_ALL;

        new_line_start += lv_text_get_next_line(&txt[line_start], font, letter_space, max_w, NULL, flag);
        if(byte_id < new_line_start || txt[new_line_start] == '\0')
            break; /*The line of 'index' letter begins at 'line_start'*/

        y += letter_height + line_space;
        line_start = new_line_start;
    }

    /*If the last character is line break then go to the next line*/
    if(byte_id > 0) {
        if((txt[byte_id - 1] == '\n' || txt[byte_id - 1] == '\r') && txt[byte_id] == '\0') {
            y += letter_height + line_space;
            line_start = byte_id;
        }
    }

    const char * bidi_txt;
    uint32_t visual_byte_pos;
#if LV_USE_BIDI
    lv_base_dir_t base_dir = lv_obj_get_style_base_dir(obj, LV_PART_MAIN);
    if(base_dir == LV_BASE_DIR_AUTO) base_dir = lv_bidi_detect_base_dir(txt);

    char * mutable_bidi_txt = NULL;
    /*Handle Bidi*/
    if(new_line_start == byte_id) {
        visual_byte_pos = base_dir == LV_BASE_DIR_RTL ? 0 : byte_id - line_start;
        bidi_txt = &txt[line_start];
    }
    else {
        uint32_t line_char_id = lv_text_encoded_get_char_id(&txt[line_start], byte_id - line_start);

        bool is_rtl;
        uint32_t visual_char_pos = lv_bidi_get_visual_pos(&txt[line_start], &mutable_bidi_txt, new_line_start - line_start,
                                                          base_dir, line_char_id, &is_rtl);
        bidi_txt = mutable_bidi_txt;
        if(is_rtl) visual_char_pos++;

        visual_byte_pos = lv_text_encoded_get_byte_id(bidi_txt, visual_char_pos);
    }
#else
    bidi_txt = &txt[line_start];
    visual_byte_pos = byte_id - line_start;
#endif

    /*Calculate the x coordinate*/
    int32_t x = lv_text_get_width(bidi_txt, visual_byte_pos, font, letter_space);
    if(char_id != line_start) x += letter_space;

    uint32_t length = new_line_start - line_start;
    calculate_x_coordinate(&x, align, bidi_txt, length, font, letter_space, &txt_coords);
    pos->x = x;
    pos->y = y;

#if LV_USE_BIDI
    if(mutable_bidi_txt) lv_free(mutable_bidi_txt);
#endif
}

uint32_t lv_label_get_letter_on(const lv_obj_t * obj, lv_point_t * pos_in, bool bidi)
{
    LV_UNUSED(bidi);
    LV_ASSERT_OBJ(obj, MY_CLASS);
    LV_ASSERT_NULL(pos_in);
    lv_label_t * label = (lv_label_t *)obj;

    lv_point_t pos;
    pos.x = pos_in->x - lv_obj_get_style_pad_left(obj, LV_PART_MAIN);
    pos.y = pos_in->y - lv_obj_get_style_pad_top(obj, LV_PART_MAIN);

    lv_area_t txt_coords;
    lv_obj_get_content_coords(obj, &txt_coords);
    const char * txt         = lv_label_get_text(obj);
    uint32_t line_start      = 0;
    uint32_t new_line_start  = 0;
    int32_t max_w = lv_area_get_width(&txt_coords);
    int32_t max_h = lv_area_get_height(&txt_coords);
    const lv_font_t * font   = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
    const int32_t line_space = lv_obj_get_style_text_line_space(obj, LV_PART_MAIN);
    const int32_t letter_space = lv_obj_get_style_text_letter_space(obj, LV_PART_MAIN);
    const int32_t letter_height = lv_font_get_line_height(font);
    int32_t y = 0;

    lv_text_flag_t flag = get_label_flags(label);

    /*Search the line of the index letter*/;
    while(txt[line_start] != '\0') {
        /*If dots will be shown, break the last visible line anywhere,
         *not only at word boundaries.*/
        bool last_line = y + letter_height + line_space + letter_height > max_h;
        if(last_line && label->long_mode == LV_LABEL_LONG_DOT) flag |= LV_TEXT_FLAG_BREAK_ALL;

        new_line_start += lv_text_get_next_line(&txt[line_start], font, letter_space, max_w, NULL, flag);

        if(pos.y <= y + letter_height) {
            /*The line is found (stored in 'line_start')*/
            /*Include the NULL terminator in the last line*/
            uint32_t tmp = new_line_start;
            uint32_t letter;
            letter = lv_text_encoded_prev(txt, &tmp);
            if(letter != '\n' && txt[new_line_start] == '\0') new_line_start++;
            break;
        }
        y += letter_height + line_space;

        line_start = new_line_start;
    }

    char * bidi_txt;

#if LV_USE_BIDI
    uint32_t txt_len = 0;
    if(bidi) {
        bidi_txt = lv_malloc(new_line_start - line_start + 1);
        txt_len = new_line_start - line_start;
        if(new_line_start > 0 && txt[new_line_start - 1] == '\0' && txt_len > 0) txt_len--;
        lv_bidi_process_paragraph(txt + line_start, bidi_txt, txt_len, lv_obj_get_style_base_dir(obj, LV_PART_MAIN), NULL, 0);
    }
    else
#endif
    {
        bidi_txt = (char *)txt + line_start;
    }

    /*Calculate the x coordinate*/
    int32_t x = 0;
    const lv_text_align_t align = lv_obj_calculate_style_text_align(obj, LV_PART_MAIN, label->text);
    uint32_t length = new_line_start - line_start;
    calculate_x_coordinate(&x, align, bidi_txt, length, font, letter_space, &txt_coords);

    uint32_t i = 0;
    uint32_t i_act = i;

    if(new_line_start > 0) {
        while(i + line_start < new_line_start) {
            /*Get the current letter and the next letter for kerning*/
            /*Be careful 'i' already points to the next character*/
            uint32_t letter;
            uint32_t letter_next;
            lv_text_encoded_letter_next_2(bidi_txt, &letter, &letter_next, &i);

            int32_t gw = lv_font_get_glyph_width(font, letter, letter_next);

            /*Finish if the x position or the last char of the next line is reached*/
            if(pos.x < x + gw || i + line_start == new_line_start ||  txt[i_act + line_start] == '\0') {
                i = i_act;
                break;
            }
            x += gw;
            x += letter_space;
            i_act = i;
        }
    }

    uint32_t logical_pos;
#if LV_USE_BIDI
    if(bidi) {
        /*Handle Bidi*/
        uint32_t cid = lv_text_encoded_get_char_id(bidi_txt, i);
        if(txt[line_start + i] == '\0') {
            logical_pos = i;
        }
        else {
            bool is_rtl;
            logical_pos = lv_bidi_get_logical_pos(&txt[line_start], NULL,
                                                  txt_len, lv_obj_get_style_base_dir(obj, LV_PART_MAIN), cid, &is_rtl);
            if(is_rtl) logical_pos++;
        }
        lv_free(bidi_txt);
    }
    else
#endif
    {
        logical_pos = lv_text_encoded_get_char_id(bidi_txt, i);
    }

    return  logical_pos + lv_text_encoded_get_char_id(txt, line_start);
}

bool lv_label_is_char_under_pos(const lv_obj_t * obj, lv_point_t * pos)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);
    LV_ASSERT_NULL(pos);

    lv_area_t txt_coords;
    lv_obj_get_content_coords(obj, &txt_coords);
    const char * txt         = lv_label_get_text(obj);
    lv_label_t * label     = (lv_label_t *)obj;
    uint32_t line_start      = 0;
    uint32_t new_line_start  = 0;
    const int32_t max_w = lv_area_get_width(&txt_coords);
    const int32_t max_h = lv_area_get_height(&txt_coords);
    const lv_font_t * font   = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
    const int32_t line_space = lv_obj_get_style_text_line_space(obj, LV_PART_MAIN);
    const int32_t letter_space = lv_obj_get_style_text_letter_space(obj, LV_PART_MAIN);
    const int32_t letter_height    = lv_font_get_line_height(font);

    lv_text_flag_t flag = get_label_flags(label);

    /*Search the line of the index letter*/
    int32_t y = 0;
    while(txt[line_start] != '\0') {
        bool last_line = y + letter_height + line_space + letter_height > max_h;
        if(last_line && label->long_mode == LV_LABEL_LONG_DOT) flag |= LV_TEXT_FLAG_BREAK_ALL;

        new_line_start += lv_text_get_next_line(&txt[line_start], font, letter_space, max_w, NULL, flag);

        if(pos->y <= y + letter_height) break; /*The line is found (stored in 'line_start')*/
        y += letter_height + line_space;

        line_start = new_line_start;
    }

    /*Calculate the x coordinate*/
    const lv_text_align_t align = lv_obj_calculate_style_text_align(obj, LV_PART_MAIN, label->text);

    int32_t x = 0;
    if(align == LV_TEXT_ALIGN_CENTER) {
        const int32_t line_w = lv_text_get_width(&txt[line_start], new_line_start - line_start, font, letter_space);
        x += lv_area_get_width(&txt_coords) / 2 - line_w / 2;
    }
    else if(align == LV_TEXT_ALIGN_RIGHT) {
        const int32_t line_w = lv_text_get_width(&txt[line_start], new_line_start - line_start, font, letter_space);
        x += lv_area_get_width(&txt_coords) - line_w;
    }

    int32_t last_x = 0;
    uint32_t i           = line_start;
    uint32_t i_current   = i;
    uint32_t letter      = '\0';
    uint32_t letter_next = '\0';

    if(new_line_start > 0) {
        while(i <= new_line_start - 1) {
            /*Get the current letter and the next letter for kerning*/
            /*Be careful 'i' already points to the next character*/
            lv_text_encoded_letter_next_2(txt, &letter, &letter_next, &i);

            last_x = x;
            x += lv_font_get_glyph_width(font, letter, letter_next);
            if(pos->x < x) {
                i = i_current;
                break;
            }
            x += letter_space;
            i_current = i;
        }
    }

    const int32_t max_diff = lv_font_get_glyph_width(font, letter, letter_next) + letter_space + 1;
    return (pos->x >= (last_x - letter_space) && pos->x <= (last_x + max_diff));
}

uint32_t lv_label_get_text_selection_start(const lv_obj_t * obj)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);

#if LV_LABEL_TEXT_SELECTION
    lv_label_t * label = (lv_label_t *)obj;
    return label->sel_start;
#else
    LV_UNUSED(obj); /*Unused*/
    return LV_LABEL_TEXT_SELECTION_OFF;
#endif
}

uint32_t lv_label_get_text_selection_end(const lv_obj_t * obj)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);

#if LV_LABEL_TEXT_SELECTION
    lv_label_t * label = (lv_label_t *)obj;
    return label->sel_end;
#else
    LV_UNUSED(obj); /*Unused*/
    return LV_LABEL_TEXT_SELECTION_OFF;
#endif
}

/*=====================
 * Other functions
 *====================*/

void lv_label_ins_text(lv_obj_t * obj, uint32_t pos, const char * txt)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);
    LV_ASSERT_NULL(txt);

    lv_label_t * label = (lv_label_t *)obj;

    /*Cannot append to static text*/
    if(label->static_txt != 0) return;

    lv_obj_invalidate(obj);

    /*Allocate space for the new text*/
    size_t old_len = lv_strlen(label->text);
    size_t ins_len = lv_strlen(txt);
    size_t new_len = ins_len + old_len;
    label->text        = lv_realloc(label->text, new_len + 1);
    LV_ASSERT_MALLOC(label->text);
    if(label->text == NULL) return;

    if(pos == LV_LABEL_POS_LAST) {
        pos = lv_text_get_encoded_length(label->text);
    }

    lv_text_ins(label->text, pos, txt);
    lv_label_set_text(obj, NULL);
}

void lv_label_cut_text(lv_obj_t * obj, uint32_t pos, uint32_t cnt)
{
    LV_ASSERT_OBJ(obj, MY_CLASS);
    lv_label_t * label = (lv_label_t *)obj;

    /*Cannot append to static text*/
    if(label->static_txt) return;

    lv_obj_invalidate(obj);

    char * label_txt = lv_label_get_text(obj);
    /*Delete the characters*/
    lv_text_cut(label_txt, pos, cnt);

    /*Refresh the label*/
    lv_label_refr_text(obj);
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

static void lv_label_constructor(const lv_obj_class_t * class_p, lv_obj_t * obj)
{
    LV_UNUSED(class_p);
    LV_TRACE_OBJ_CREATE("begin");

    lv_label_t * label = (lv_label_t *)obj;

    label->text       = NULL;
    label->static_txt = 0;
    label->dot_end    = LV_LABEL_DOT_END_INV;
    label->long_mode  = LV_LABEL_LONG_WRAP;
    lv_point_set(&label->offset, 0, 0);

#if LV_LABEL_LONG_TXT_HINT
    label->hint.line_start = -1;
    label->hint.coord_y    = 0;
    label->hint.y          = 0;
#endif

#if LV_LABEL_TEXT_SELECTION
    label->sel_start = LV_DRAW_LABEL_NO_TXT_SEL;
    label->sel_end   = LV_DRAW_LABEL_NO_TXT_SEL;
#endif
    label->dot.tmp_ptr   = NULL;
    label->dot_tmp_alloc = 0;

    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_long_mode(obj, LV_LABEL_LONG_WRAP);
    lv_label_set_text(obj, LV_LABEL_DEFAULT_TEXT);

    LV_TRACE_OBJ_CREATE("finished");
}

static void lv_label_destructor(const lv_obj_class_t * class_p, lv_obj_t * obj)
{
    LV_UNUSED(class_p);
    lv_label_t * label = (lv_label_t *)obj;

    lv_label_dot_tmp_free(obj);
    if(!label->static_txt) lv_free(label->text);
    label->text = NULL;
}

static void lv_label_event(const lv_obj_class_t * class_p, lv_event_t * e)
{
    LV_UNUSED(class_p);

    /*Call the ancestor's event handler*/
    const lv_result_t res = lv_obj_event_base(MY_CLASS, e);
    if(res != LV_RESULT_OK) return;

    const lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * obj = lv_event_get_current_target(e);

    if((code == LV_EVENT_STYLE_CHANGED) || (code == LV_EVENT_SIZE_CHANGED)) {
        /*Revert dots for proper refresh*/
        lv_label_revert_dots(obj);
        lv_label_refr_text(obj);
    }
    else if(code == LV_EVENT_REFR_EXT_DRAW_SIZE) {
        /* Italic or other non-typical letters can be drawn of out of the object.
         * It happens if box_w + ofs_x > adw_w in the glyph.
         * To avoid this add some extra draw area.
         * font_h / 4 is an empirical value. */
        const lv_font_t * font = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
        const int32_t font_h = lv_font_get_line_height(font);
        lv_event_set_ext_draw_size(e, font_h / 4);
    }
    else if(code == LV_EVENT_GET_SELF_SIZE) {
        lv_label_t * label = (lv_label_t *)obj;
        if(label->invalid_size_cache) {
            const lv_font_t * font = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
            int32_t letter_space = lv_obj_get_style_text_letter_space(obj, LV_PART_MAIN);
            int32_t line_space = lv_obj_get_style_text_line_space(obj, LV_PART_MAIN);
            lv_text_flag_t flag = LV_TEXT_FLAG_NONE;
            if(label->expand != 0) flag |= LV_TEXT_FLAG_EXPAND;

            int32_t w = lv_obj_get_content_width(obj);
            if(lv_obj_get_style_width(obj, LV_PART_MAIN) == LV_SIZE_CONTENT && !obj->w_layout) w = LV_COORD_MAX;
            else w = lv_obj_get_content_width(obj);

            w = LV_MIN(w, lv_obj_get_style_max_width(obj, 0));

            lv_text_get_size(&label->size_cache, label->text, font, letter_space, line_space, w, flag);
            label->invalid_size_cache = false;
        }

        lv_point_t * self_size = lv_event_get_param(e);
        self_size->x = LV_MAX(self_size->x, label->size_cache.x);
        self_size->y = LV_MAX(self_size->y, label->size_cache.y);
    }
    else if(code == LV_EVENT_DRAW_MAIN) {
        draw_main(e);
    }
}

static void draw_main(lv_event_t * e)
{
    lv_obj_t * obj = lv_event_get_current_target(e);
    lv_label_t * label = (lv_label_t *)obj;
    lv_layer_t * layer = lv_event_get_layer(e);

    lv_area_t txt_coords;
    lv_obj_get_content_coords(obj, &txt_coords);

    lv_text_flag_t flag = get_label_flags(label);

    lv_draw_label_dsc_t label_draw_dsc;
    lv_draw_label_dsc_init(&label_draw_dsc);
    label_draw_dsc.text = label->text;
    label_draw_dsc.ofs_x = label->offset.x;
    label_draw_dsc.ofs_y = label->offset.y;
#if LV_LABEL_LONG_TXT_HINT
    if(label->long_mode != LV_LABEL_LONG_SCROLL_CIRCULAR && lv_area_get_height(&txt_coords) >= LV_LABEL_HINT_HEIGHT_LIMIT) {
        label_draw_dsc.hint = &label->hint;
    }
#endif

    label_draw_dsc.flag = flag;
    lv_obj_init_draw_label_dsc(obj, LV_PART_MAIN, &label_draw_dsc);
    lv_bidi_calculate_align(&label_draw_dsc.align, &label_draw_dsc.bidi_dir, label->text);

    label_draw_dsc.sel_start = lv_label_get_text_selection_start(obj);
    label_draw_dsc.sel_end = lv_label_get_text_selection_end(obj);
    if(label_draw_dsc.sel_start != LV_DRAW_LABEL_NO_TXT_SEL && label_draw_dsc.sel_end != LV_DRAW_LABEL_NO_TXT_SEL) {
        label_draw_dsc.sel_color = lv_obj_get_style_text_color_filtered(obj, LV_PART_SELECTED);
        label_draw_dsc.sel_bg_color = lv_obj_get_style_bg_color(obj, LV_PART_SELECTED);
    }

    /* In SCROLL and SCROLL_CIRCULAR mode the CENTER and RIGHT are pointless, so remove them.
     * (In addition, they will create misalignment in this situation)*/
    /* MESHPUNK: scroll_x_update() has compared the text's width with the box; no measuring here */
    if(LONG_MODE_IS_SCROLL(label->long_mode) && label->scroll_over) {
        label_draw_dsc.align = LV_TEXT_ALIGN_LEFT;
    }

    lv_area_t txt_clip;
    lv_area_t txt_area = txt_coords;
    /* MESHPUNK: a one-line text in a scroll mode is clipped at the box's sides only, so its letters'
     * tails show as they do in the other modes */
    if(LONG_MODE_IS_SCROLL(label->long_mode)) {
        if(label->scroll_one_line) scroll_line_area(obj, &txt_area);
    }
    /* MESHPUNK: in the other modes the text is not clipped to `txt_clip`; the test below lets the strips
     * of a partial refresh through that hold only the letters' parts out of the content box */
    else {
        const int32_t ext = lv_obj_get_ext_draw_size(obj);
        lv_area_increase(&txt_area, ext, ext);
    }
    bool is_common = lv_area_intersect(&txt_clip, &txt_area, &layer->_clip_area);
    if(!is_common) {
        return;
    }

    if(label->long_mode == LV_LABEL_LONG_WRAP) {
        int32_t s = lv_obj_get_scroll_top(obj);
        lv_area_move(&txt_coords, 0, -s);
        txt_coords.y2 = obj->coords.y2;
    }
    if(LONG_MODE_IS_SCROLL(label->long_mode)) {
        const lv_area_t clip_area_ori = layer->_clip_area;
        if(label->offset.x == 0 && label->scroll_rest_w != 0) {
            /* MESHPUNK: at rest a text wider than the box ends at a whole letter, and dots follow */
            lv_area_t rest_clip = txt_clip;
            const int32_t rest_x2 = txt_coords.x1 + label->scroll_rest_w - 1;
            if(rest_clip.x2 > rest_x2) rest_clip.x2 = rest_x2;
            if(rest_clip.x2 >= rest_clip.x1) {
                layer->_clip_area = rest_clip;
                lv_draw_label(layer, &label_draw_dsc, &txt_coords);
            }

            lv_draw_label_dsc_t dots_dsc = label_draw_dsc;
            dots_dsc.text = "...";
            dots_dsc.hint = NULL;
            dots_dsc.sel_start = LV_DRAW_LABEL_NO_TXT_SEL;
            dots_dsc.sel_end = LV_DRAW_LABEL_NO_TXT_SEL;
            lv_area_t dots_coords = txt_coords;
            dots_coords.x1 += label->scroll_rest_w;
            layer->_clip_area = txt_clip;
            lv_draw_label(layer, &dots_dsc, &dots_coords);
        }
        else {
            /* MESHPUNK: a moving text is drawn from its first letter near the box. A selection counts
             * letters from the text's start, so a text with one is drawn from there. */
            if(label->scroll_over && label->scroll_one_line &&
               (label_draw_dsc.sel_start == LV_DRAW_LABEL_NO_TXT_SEL || label_draw_dsc.sel_end == LV_DRAW_LABEL_NO_TXT_SEL)) {
                scroll_skip_update(label, label_draw_dsc.font, label_draw_dsc.letter_space);
                label_draw_dsc.text = label->text + label->scroll_skip_i;
                label_draw_dsc.ofs_x = label->offset.x + label->scroll_skip_w;
            }
            layer->_clip_area = txt_clip;
            lv_draw_label(layer, &label_draw_dsc, &txt_coords);
            label_draw_dsc.text = label->text;
            label_draw_dsc.ofs_x = label->offset.x;
        }
        layer->_clip_area = clip_area_ori;
    }
    else {
        lv_draw_label(layer, &label_draw_dsc, &txt_coords);
    }

    lv_area_t clip_area_ori = layer->_clip_area;
    layer->_clip_area = txt_clip;

    if(LONG_MODE_IS_CIRCULAR(label->long_mode)) {
        if(label->scroll_over) {
            /* MESHPUNK: the second copy of a text that rolls horizontally, one pass behind the first.
             * It is drawn only while the text moves and once its start has entered the box. */
            if(label->offset.x != 0 && label->offset.x + label->scroll_dist < lv_area_get_width(&txt_coords)) {
                label_draw_dsc.ofs_x = label->offset.x + label->scroll_dist;
                label_draw_dsc.ofs_y = label->offset.y;

                lv_draw_label(layer, &label_draw_dsc, &txt_coords);
            }
        }
        else if(label->offset.y != 0) {
            /*Draw the text again below the original to make a circular effect.
             *MESHPUNK: only LV_LABEL_LONG_SCROLL_CIRCULAR moves offset.y; at offset 0 the copy lies outside the box.*/
            lv_point_t size;
            lv_text_get_size(&size, label->text, label_draw_dsc.font, label_draw_dsc.letter_space, label_draw_dsc.line_space,
                             LV_COORD_MAX, flag);

            if(size.y > lv_area_get_height(&txt_coords)) {
                label_draw_dsc.ofs_x = label->offset.x;
                label_draw_dsc.ofs_y = label->offset.y + size.y + lv_font_get_line_height(label_draw_dsc.font);

                lv_draw_label(layer, &label_draw_dsc, &txt_coords);
            }
        }
    }

    layer->_clip_area = clip_area_ori;
}

static void overwrite_anim_property(lv_anim_t * dest, const lv_anim_t * src, lv_label_long_mode_t mode)
{
    switch(mode) {
        case LV_LABEL_LONG_SCROLL:
            /** If the dest animation is already running, overwrite is not allowed */
            if(dest->act_time <= 0)
                dest->act_time = src->act_time;
            dest->repeat_cnt = src->repeat_cnt;
            dest->repeat_delay = src->repeat_delay;
            dest->completed_cb = src->completed_cb;
            dest->playback_delay = src->playback_delay;
            break;
        case LV_LABEL_LONG_SCROLL_CIRCULAR:
            /** If the dest animation is already running, overwrite is not allowed */
            if(dest->act_time <= 0)
                dest->act_time = src->act_time;
            dest->repeat_cnt = src->repeat_cnt;
            dest->repeat_delay = src->repeat_delay;
            dest->completed_cb = src->completed_cb;
            break;
        default:
            break;
    }
}

/**
 * Refresh the label with its text stored in its extended data
 * @param label pointer to a label object
 */
static void lv_label_refr_text(lv_obj_t * obj)
{
    lv_label_t * label = (lv_label_t *)obj;
    if(label->text == NULL) return;
#if LV_LABEL_LONG_TXT_HINT
    label->hint.line_start = -1; /*The hint is invalid if the text changes*/
#endif
    label->invalid_size_cache = true;

    lv_area_t txt_coords;
    lv_obj_get_content_coords(obj, &txt_coords);
    int32_t max_w         = lv_area_get_width(&txt_coords);
    const lv_font_t * font   = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
    int32_t line_space = lv_obj_get_style_text_line_space(obj, LV_PART_MAIN);
    int32_t letter_space = lv_obj_get_style_text_letter_space(obj, LV_PART_MAIN);

    /*Calc. the height and longest line*/
    lv_point_t size;
    lv_text_flag_t flag = get_label_flags(label);

    lv_text_get_size(&size, label->text, font, letter_space, line_space, max_w, flag);

    lv_obj_refresh_self_size(obj);

    /*In scroll mode start an offset animation*/
    if(label->long_mode == LV_LABEL_LONG_SCROLL) {
        const lv_anim_t * anim_template = lv_obj_get_style_anim(obj, LV_PART_MAIN);
        uint32_t anim_time = lv_obj_get_style_anim_duration(obj, LV_PART_MAIN);
        if(anim_time == 0) anim_time = LV_LABEL_DEF_SCROLL_SPEED;
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, obj);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_playback_delay(&a, LV_LABEL_SCROLL_DELAY);
        lv_anim_set_repeat_delay(&a, a.playback_delay);

        /* MESHPUNK: the horizontal scroll is scroll_x_update()'s; `a` serves the vertical one below */
        bool hor_anim = scroll_x_update(obj, size.x, lv_area_get_width(&txt_coords), font, letter_space);

        /* MESHPUNK: a one-line text never rolls vertically, also not in a box lower than its line */
        if(size.y > lv_area_get_height(&txt_coords) && hor_anim == false && !label->scroll_one_line) {
            lv_anim_set_values(&a, 0, lv_area_get_height(&txt_coords) - size.y - (lv_font_get_line_height(font)));
            lv_anim_set_exec_cb(&a, set_ofs_y_anim);

            lv_anim_t * anim_cur = lv_anim_get(obj, set_ofs_y_anim);
            int32_t act_time = 0;
            bool playback_now = false;
            if(anim_cur) {
                act_time = anim_cur->act_time;
                playback_now = anim_cur->playback_now;
            }
            if(act_time < a.duration) {
                a.act_time = act_time;      /*To keep the old position*/
                a.early_apply = 0;
                if(playback_now) {
                    a.playback_now = 1;
                    /*Swap the start and end values*/
                    int32_t tmp;
                    tmp      = a.start_value;
                    a.start_value = a.end_value;
                    a.end_value   = tmp;
                }
            }

            lv_anim_set_duration(&a, anim_time);
            lv_anim_set_playback_duration(&a, a.duration);

            /*If a template animation exists, overwrite some property*/
            if(anim_template)
                overwrite_anim_property(&a, anim_template, label->long_mode);
            lv_anim_start(&a);
        }
        else {
            /*Delete the offset animation if not required*/
            lv_anim_delete(obj, set_ofs_y_anim);
            label->offset.y = 0;
        }
    }
    /*In roll inf. mode keep the size but start offset animations*/
    else if(label->long_mode == LV_LABEL_LONG_SCROLL_CIRCULAR) {
        const lv_anim_t * anim_template = lv_obj_get_style_anim(obj, LV_PART_MAIN);
        uint32_t anim_time = lv_obj_get_style_anim_duration(obj, LV_PART_MAIN);
        if(anim_time == 0) anim_time = LV_LABEL_DEF_SCROLL_SPEED;
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, obj);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);

        /* MESHPUNK: the horizontal scroll is scroll_x_update()'s; `a` serves the vertical one below */
        bool hor_anim = scroll_x_update(obj, size.x, lv_area_get_width(&txt_coords), font, letter_space);

        /* MESHPUNK: a one-line text never rolls vertically, also not in a box lower than its line */
        if(size.y > lv_area_get_height(&txt_coords) && hor_anim == false && !label->scroll_one_line) {
            lv_anim_set_values(&a, 0, -size.y - (lv_font_get_line_height(font)));
            lv_anim_set_exec_cb(&a, set_ofs_y_anim);
            lv_anim_set_duration(&a, anim_time);

            lv_anim_t * anim_cur = lv_anim_get(obj, set_ofs_y_anim);
            int32_t act_time = anim_cur ? anim_cur->act_time : 0;

            /*If a template animation exists, overwrite some property*/
            if(anim_template) {
                overwrite_anim_property(&a, anim_template, label->long_mode);
            }
            else if(act_time < a.duration) {
                a.act_time = act_time;      /*To keep the old position when the label text is updated mid-scrolling*/
                a.early_apply = 0;
            }

            lv_anim_start(&a);
        }
        else {
            /*Delete the offset animation if not required*/
            lv_anim_delete(obj, set_ofs_y_anim);
            label->offset.y = 0;
        }
    }
    /* MESHPUNK: these two roll horizontally only */
    else if(label->long_mode == LV_LABEL_LONG_SCROLL_ONCE || label->long_mode == LV_LABEL_LONG_SCROLL_FOCUS) {
        scroll_x_update(obj, size.x, lv_area_get_width(&txt_coords), font, letter_space);
    }
    else if(label->long_mode == LV_LABEL_LONG_DOT) {
        if(size.y <= lv_area_get_height(&txt_coords)) { /*No dots are required, the text is short enough*/
            label->dot_end = LV_LABEL_DOT_END_INV;
        }
        else if(size.y <= lv_font_get_line_height(font)) { /*No dots are required for one-line texts*/
            label->dot_end = LV_LABEL_DOT_END_INV;
        }
        else if(lv_text_get_encoded_length(label->text) <= LV_LABEL_DOT_NUM) {   /*Don't turn to dots all the characters*/
            label->dot_end = LV_LABEL_DOT_END_INV;
        }
        else {
            lv_point_t p;
            int32_t y_overed;
            p.x = lv_area_get_width(&txt_coords) -
                  (lv_font_get_glyph_width(font, '.', '.') + letter_space) *
                  LV_LABEL_DOT_NUM; /*Shrink with dots*/
            p.y = lv_area_get_height(&txt_coords);
            y_overed = p.y %
                       (lv_font_get_line_height(font) + line_space); /*Round down to the last line*/
            if(y_overed >= lv_font_get_line_height(font)) {
                p.y -= y_overed;
                p.y += lv_font_get_line_height(font);
            }
            else {
                p.y -= y_overed;
                p.y -= line_space;
            }

            uint32_t letter_id = lv_label_get_letter_on(obj, &p, false);

            /*Be sure there is space for the dots*/
            size_t txt_len = lv_strlen(label->text);
            uint32_t byte_id     = lv_text_encoded_get_byte_id(label->text, letter_id);
            while(byte_id + LV_LABEL_DOT_NUM > txt_len) {
                lv_text_encoded_prev(label->text, &byte_id);
                letter_id--;
            }

            /*Save letters under the dots and replace them with dots*/
            uint32_t byte_id_ori = byte_id;
            uint32_t i;
            uint8_t len = 0;
            for(i = 0; i <= LV_LABEL_DOT_NUM; i++) {
                len += lv_text_encoded_size(&label->text[byte_id]);
                lv_text_encoded_next(label->text, &byte_id);
                if(len > LV_LABEL_DOT_NUM || byte_id > txt_len) {
                    break;
                }
            }

            if(lv_label_set_dot_tmp(obj, &label->text[byte_id_ori], len)) {
                for(i = 0; i < LV_LABEL_DOT_NUM; i++) {
                    label->text[byte_id_ori + i] = '.';
                }
                label->text[byte_id_ori + LV_LABEL_DOT_NUM] = '\0';
                label->dot_end                              = letter_id + LV_LABEL_DOT_NUM;
            }
        }
    }
    else if(label->long_mode == LV_LABEL_LONG_CLIP) {
        /*Do nothing*/
    }

    lv_obj_invalidate(obj);
}

static void lv_label_revert_dots(lv_obj_t * obj)
{
    lv_label_t * label = (lv_label_t *)obj;

    if(label->long_mode != LV_LABEL_LONG_DOT) return;
    if(label->dot_end == LV_LABEL_DOT_END_INV) return;

    const uint32_t letter_i = label->dot_end - LV_LABEL_DOT_NUM;
    const uint32_t byte_i = lv_text_encoded_get_byte_id(label->text, letter_i);

    /*Restore the characters*/
    uint8_t i = 0;
    char * dot_tmp = lv_label_get_dot_tmp(obj);
    while(label->text[byte_i + i] != '\0') {
        label->text[byte_i + i] = dot_tmp[i];
        i++;
    }
    label->text[byte_i + i] = dot_tmp[i];

    lv_label_dot_tmp_free(obj);

    label->dot_end = LV_LABEL_DOT_END_INV;
}

/**
 * Store `len` characters from `data`. Allocates space if necessary.
 *
 * @param label pointer to label object
 * @param len Number of characters to store.
 * @return true on success.
 */
static bool lv_label_set_dot_tmp(lv_obj_t * obj, char * data, uint32_t len)
{

    lv_label_t * label = (lv_label_t *)obj;
    lv_label_dot_tmp_free(obj); /*Deallocate any existing space*/
    if(len > sizeof(char *)) {
        /*Memory needs to be allocated. Allocates an additional byte
         *for a NULL-terminator so it can be copied.*/
        label->dot.tmp_ptr = lv_malloc(len + 1);
        if(label->dot.tmp_ptr == NULL) {
            LV_LOG_ERROR("Failed to allocate memory for dot_tmp_ptr");
            return false;
        }
        lv_memcpy(label->dot.tmp_ptr, data, len);
        label->dot.tmp_ptr[len] = '\0';
        label->dot_tmp_alloc    = true;
    }
    else {
        /*Characters can be directly stored in object*/
        label->dot_tmp_alloc = false;
        lv_memcpy(label->dot.tmp, data, len);
    }
    return true;
}

/**
 * Get the stored dot_tmp characters
 * @param label pointer to label object
 * @return char pointer to a stored characters. Is *not* necessarily NULL-terminated.
 */
static char * lv_label_get_dot_tmp(lv_obj_t * obj)
{
    lv_label_t * label = (lv_label_t *)obj;
    if(label->dot_tmp_alloc) {
        return label->dot.tmp_ptr;
    }
    else {
        return label->dot.tmp;
    }
}

/**
 * Free the dot_tmp_ptr field if it was previously allocated.
 * Always clears the field
 * @param label pointer to label object.
 */
static void lv_label_dot_tmp_free(lv_obj_t * obj)
{
    lv_label_t * label = (lv_label_t *)obj;
    if(label->dot_tmp_alloc && label->dot.tmp_ptr) {
        lv_free(label->dot.tmp_ptr);
    }
    label->dot_tmp_alloc = false;
    label->dot.tmp_ptr   = NULL;
}

static void set_ofs_x_anim(void * obj, int32_t v)
{
    lv_label_t * label = (lv_label_t *)obj;
    if(label->offset.x == v) return;
    label->offset.x    = v;

    /* MESHPUNK: only what draw_main clips the text to is redrawn */
    lv_area_t area;
    if(label->scroll_one_line) scroll_line_area(obj, &area);
    else lv_obj_get_content_coords(obj, &area);
    lv_obj_invalidate_area(obj, &area);
}

static void set_ofs_y_anim(void * obj, int32_t v)
{
    lv_label_t * label = (lv_label_t *)obj;
    label->offset.y    = v;
    lv_obj_invalidate(obj);
}

/**
 * MESHPUNK: start, keep or stop the horizontal scroll of a label in one of the four scroll modes.
 * The pass time is the label's `anim_duration` style when set, else the distance at
 * LV_LABEL_SCROLL_SPEED. The `anim` style is not read.
 * @param obj           pointer to a label
 * @param text_w        width of the text on one line
 * @param box_w         width of the label's content box
 * @param font          the label's font
 * @param letter_space  the label's letter space
 * @return              true: the text is wider than the box and an animation moves it or waits to
 */
static bool scroll_x_update(lv_obj_t * obj, int32_t text_w, int32_t box_w, const lv_font_t * font,
                            int32_t letter_space)
{
    lv_label_t * label = (lv_label_t *)obj;
    const lv_label_long_mode_t mode = label->long_mode;
    const bool over = text_w > box_w;
    bool restart = false;

    /*A new text, or a text that fitted until now, is owed one pass*/
    if(mode == LV_LABEL_LONG_SCROLL_ONCE) {
        const uint16_t hash = scroll_text_hash(label->text);
        if(hash != label->scroll_text_hash || (over && !label->scroll_over)) {
            label->scroll_text_hash = hash;
            label->scroll_once = 1;
            restart = true;
        }
    }

    const char * line_end = label->text;
    while(*line_end != '\0' && *line_end != '\n' && *line_end != '\r') line_end++;

    label->scroll_over = over;
    label->scroll_one_line = *line_end == '\0';
    if(label->scroll_one_line) scroll_measure_ext(label, font);
    label->scroll_rest_w = over && label->scroll_one_line ? scroll_rest_width(label->text, font, letter_space, box_w) : 0;
    label->scroll_skip_i = 0;
    label->scroll_skip_w = 0;

    bool want = over;
    bool loop = true;
    if(over && (mode == LV_LABEL_LONG_SCROLL_ONCE || mode == LV_LABEL_LONG_SCROLL_FOCUS)) {
        if(focus_item_focused(obj)) {
            label->scroll_once = 0;
        }
        else {
            want = label->scroll_once;
            loop = false;
        }
    }

    if(!want) {
        lv_anim_delete(obj, set_ofs_x_anim);
        label->offset.x = 0;
        label->scroll_dist = 0;
        return false;
    }

    const bool back_and_forth = mode == LV_LABEL_LONG_SCROLL;
    int32_t end;
    if(back_and_forth) {
        label->scroll_dist = 0;
        end = box_w - text_w;
    }
    else {
        label->scroll_dist = text_w + lv_font_get_glyph_width(font, ' ', ' ') * LV_LABEL_WAIT_CHAR_COUNT;
        end = -label->scroll_dist;
    }

    uint32_t duration = lv_obj_get_style_anim_duration(obj, LV_PART_MAIN);
    if(duration == 0) duration = (uint32_t)LV_ABS(end) * 1000 / LV_LABEL_SCROLL_SPEED;
    if(duration == 0) duration = 1;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, set_ofs_x_anim);
    lv_anim_set_values(&a, 0, end);
    lv_anim_set_duration(&a, duration);
    lv_anim_set_delay(&a, LV_LABEL_SCROLL_PAUSE);
    lv_anim_set_repeat_delay(&a, LV_LABEL_SCROLL_PAUSE);
    lv_anim_set_repeat_count(&a, loop ? LV_ANIM_REPEAT_INFINITE : 1);
    if(back_and_forth) {
        lv_anim_set_path_cb(&a, scroll_path_linear);
        lv_anim_set_playback_duration(&a, duration);
        lv_anim_set_playback_delay(&a, LV_LABEL_SCROLL_PAUSE);
    }
    else {
        lv_anim_set_path_cb(&a, scroll_path_circular);
        if(!loop) lv_anim_set_completed_cb(&a, scroll_once_done);
    }

    /*A scroll under way keeps its place in time, a rest included, when the text or the box changes*/
    const lv_anim_t * anim_cur = restart ? NULL : lv_anim_get(obj, set_ofs_x_anim);
    const bool keep = anim_cur != NULL;
    if(keep) {
        a.act_time = anim_cur->act_time;
        a.early_apply = 0;
        if(back_and_forth && anim_cur->playback_now) {
            a.playback_now = 1;
            a.start_value = end;
            a.end_value = 0;
        }
    }
    lv_anim_delete(obj, set_ofs_x_anim);
    if(!keep) label->offset.x = 0;

    lv_anim_start(&a);
    return true;
}

/**
 * MESHPUNK: width of the leading whole letters of `txt` (one line) that fit in `box_w` with
 * LV_LABEL_DOT_NUM dots after them.
 * @return      the width; 0 if not one letter fits
 */
static uint16_t scroll_rest_width(const char * txt, const lv_font_t * font, int32_t letter_space, int32_t box_w)
{
    const int32_t room = box_w - (lv_font_get_glyph_width(font, '.', '.') + letter_space) * LV_LABEL_DOT_NUM;
    int32_t w = 0;
    uint32_t i = 0;
    while(txt[i] != '\0') {
        uint32_t letter;
        uint32_t letter_next;
        lv_text_encoded_letter_next_2(txt, &letter, &letter_next, &i);

        int32_t letter_w = lv_font_get_glyph_width(font, letter, letter_next);
        if(letter_w > 0) letter_w += letter_space;
        if(w + letter_w > room) break;
        w += letter_w;
    }
    return (uint16_t)LV_CLAMP(0, w, UINT16_MAX);
}

/**
 * MESHPUNK: set `scroll_skip_i` and `scroll_skip_w` for the label's present offset: the letters that
 * end a line height or more left of the box are skipped. It goes on from the last call's letter;
 * when the text has moved right past that one it starts again from the first letter.
 */
static void scroll_skip_update(lv_label_t * label, const lv_font_t * font, int32_t letter_space)
{
    if(label->text == NULL) return;

    const int32_t limit = -lv_font_get_line_height(font) - label->offset.x;
    uint32_t i = label->scroll_skip_i;
    int32_t w = label->scroll_skip_w;
    if(w > limit) {
        i = 0;
        w = 0;
    }

    while(label->text[i] != '\0') {
        uint32_t next = i;
        uint32_t letter;
        uint32_t letter_next;
        lv_text_encoded_letter_next_2(label->text, &letter, &letter_next, &next);

        int32_t letter_w = lv_font_get_glyph_width(font, letter, letter_next);
        if(letter_w > 0) letter_w += letter_space;
        if(w + letter_w > limit || w + letter_w > UINT16_MAX || next > UINT16_MAX) break;
        i = next;
        w += letter_w;
    }
    label->scroll_skip_i = (uint16_t)i;
    label->scroll_skip_w = (uint16_t)w;
}

/**
 * MESHPUNK: set `scroll_ext_top` and `scroll_ext_bottom` from the letters of the label's text.
 * draw_letter() in lv_draw_label.c places a letter by the same terms.
 */
static void scroll_measure_ext(lv_label_t * label, const lv_font_t * font)
{
    const int32_t line_h = lv_font_get_line_height(font);
    int32_t top = 0;
    int32_t bottom = 0;
    uint32_t i = 0;
    while(label->text[i] != '\0') {
        const uint32_t letter = lv_text_encoded_next(label->text, &i);
        if(lv_text_is_marker(letter)) continue;

        lv_font_glyph_dsc_t g;
        lv_font_get_glyph_dsc(font, &g, letter, '\0');
        if(g.box_w == 0 || g.box_h == 0) continue;

        const int32_t y1 = font->line_height - font->base_line - g.box_h - g.ofs_y;
        top = LV_MAX(top, -y1);
        bottom = LV_MAX(bottom, y1 + g.box_h - line_h);
    }
    label->scroll_ext_top = (uint8_t)LV_MIN(top, UINT8_MAX);
    label->scroll_ext_bottom = (uint8_t)LV_MIN(bottom, UINT8_MAX);
}

/**
 * MESHPUNK: the area a one-line text in a scroll mode is drawn in: the content box's width, and the
 * rows its letters reach, no farther than the label's extra draw size.
 */
static void scroll_line_area(const lv_obj_t * obj, lv_area_t * area)
{
    const lv_label_t * label = (const lv_label_t *)obj;
    const int32_t ext = lv_obj_get_ext_draw_size(obj);

    lv_obj_get_content_coords(obj, area);
    area->y2 = area->y1 + lv_font_get_line_height(lv_obj_get_style_text_font(obj, LV_PART_MAIN)) - 1 +
               label->scroll_ext_bottom;
    area->y1 -= label->scroll_ext_top;
    area->y1 = LV_MAX(area->y1, obj->coords.y1 - ext);
    area->y2 = LV_MIN(area->y2, obj->coords.y2 + ext);
}

/** MESHPUNK: 16 bit FNV-1a hash of a text */
static uint16_t scroll_text_hash(const char * txt)
{
    uint32_t h = 2166136261u;
    while(*txt) {
        h ^= (uint8_t) * txt++;
        h *= 16777619u;
    }
    return (uint16_t)(h ^ (h >> 16));
}

/**
 * MESHPUNK: the path of a circular pass: linear, and at its end the start value. The second copy
 * of the text stands at the start position then, so the picture does not change.
 */
static int32_t scroll_path_circular(const lv_anim_t * a)
{
    if(a->act_time >= a->duration) return a->start_value;
    return scroll_path_linear(a);
}

/**
 * MESHPUNK: a linear path exact to the pixel. lv_anim_path_linear() has 1024 steps, which moves
 * a text wider than that by more than a pixel a step.
 */
static int32_t scroll_path_linear(const lv_anim_t * a)
{
    if(a->act_time >= a->duration) return a->end_value;
    return a->start_value + (int32_t)(((int64_t)(a->end_value - a->start_value) * a->act_time) / a->duration);
}

/** MESHPUNK: the one pass of LV_LABEL_LONG_SCROLL_ONCE is over */
static void scroll_once_done(lv_anim_t * a)
{
    lv_label_t * label = (lv_label_t *)a->var;
    label->scroll_once = 0;
}

/**
 * MESHPUNK: tells whether a label's focus item is focused: its nearest ancestor (or itself) in
 * LV_STATE_FOCUSED, unless that one is a gridnav container, which is focused while one of its
 * children is the focus item.
 */
static bool focus_item_focused(lv_obj_t * obj)
{
    while(obj) {
        if(lv_obj_has_state(obj, LV_STATE_FOCUSED)) {
#if LV_USE_GRIDNAV
            return !lv_gridnav_is_container(obj);
#else
            return true;
#endif
        }
        obj = lv_obj_get_parent(obj);
    }
    return false;
}

/** MESHPUNK: lv_label_focus_changed()'s visit of one object */
static lv_obj_tree_walk_res_t focus_walk_cb(lv_obj_t * obj, void * user_data)
{
    LV_UNUSED(user_data);
    if(!lv_obj_check_type(obj, MY_CLASS)) return LV_OBJ_TREE_WALK_NEXT;

    lv_label_t * label = (lv_label_t *)obj;
    if(label->long_mode != LV_LABEL_LONG_SCROLL_ONCE && label->long_mode != LV_LABEL_LONG_SCROLL_FOCUS) {
        return LV_OBJ_TREE_WALK_NEXT;
    }

    /*A label at rest whose focus item is not focused stays as it is*/
    if(label->scroll_over && (focus_item_focused(obj) || lv_anim_get(obj, set_ofs_x_anim) != NULL)) {
        lv_label_refr_text(obj);
    }
    return LV_OBJ_TREE_WALK_NEXT;
}

static size_t get_text_length(const char * text)
{
    size_t len = 0;
#if LV_USE_ARABIC_PERSIAN_CHARS
    len = lv_text_ap_calc_bytes_count(text);
#else
    len = lv_strlen(text) + 1;
#endif

    return len;
}

static void copy_text_to_label(lv_label_t * label, const char * text)
{
#if LV_USE_ARABIC_PERSIAN_CHARS
    lv_text_ap_proc(text, label->text);
#else
    lv_strcpy(label->text, text);
#endif
}

static lv_text_flag_t get_label_flags(lv_label_t * label)
{
    lv_text_flag_t flag = LV_TEXT_FLAG_NONE;

    if(label->expand) flag |= LV_TEXT_FLAG_EXPAND;

    lv_obj_t * obj = (lv_obj_t *) label;
    if(lv_obj_get_style_width(obj, LV_PART_MAIN) == LV_SIZE_CONTENT &&
       lv_obj_get_style_max_width(obj, LV_PART_MAIN) == LV_COORD_MAX &&
       !obj->w_layout) {
        flag |= LV_TEXT_FLAG_FIT;
    }

    return flag;
}

/* Function created because of this pattern be used in multiple functions */
static void calculate_x_coordinate(int32_t * x, const lv_text_align_t align, const char * txt, uint32_t length,
                                   const lv_font_t * font, int32_t letter_space, lv_area_t * txt_coords)
{
    if(align == LV_TEXT_ALIGN_CENTER) {
        const int32_t line_w = lv_text_get_width(txt, length, font, letter_space);
        *x += lv_area_get_width(txt_coords) / 2 - line_w / 2;
    }
    else if(align == LV_TEXT_ALIGN_RIGHT) {
        const int32_t line_w = lv_text_get_width(txt, length, font, letter_space);
        *x += lv_area_get_width(txt_coords) - line_w;
    }
    else {
        /* Nothing to do */
    }
}

#endif
