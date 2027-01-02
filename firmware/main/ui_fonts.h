/* Fonts converted from Cinzel and Inter (SIL Open Font License, see fonts/OFL-*.txt). */
#pragma once
#include "lvgl.h"

LV_FONT_DECLARE(font_cinzel_56);       /* Cinzel Medium 56: distances, headings, messages */
LV_FONT_DECLARE(font_cinzel_bold_46);  /* Cinzel Bold 46: "N" */
LV_FONT_DECLARE(font_cinzel_30);       /* Cinzel Regular 30: E S W, titles */
LV_FONT_DECLARE(font_inter_22);        /* Inter SemiBold 22: small captions */
LV_FONT_DECLARE(font_inter_36);        /* Inter SemiBold 36: the intro's scripture */

void ui_compass_build(lv_obj_t *scr);

/* Journey info on the compass screen during a travel task (NULL hides it). */
#include "journey.h"
void ui_compass_journey(const jv_view_t *v);
bool ui_compass_in_journey(void);
