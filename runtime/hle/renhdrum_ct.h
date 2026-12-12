// Captain Toad's touch pointer states, for the R2 trigger (runtime/hle/renhdrum.c, captain_toad.c's hooks)
#pragma once
enum { RH_TP_NONE, RH_TP_KNOCK, RH_TP_HOLD, RH_TP_STROKE, RH_TP_BURN, RH_TP_GRAB_START, RH_TP_GRAB, RH_TP_THROW,
       RH_TP_TOUCH,   // (ZR pressed on something: captain_toad.c ct_touch_trig)
       RH_TP_SPIN };  // (a coin spun with the pointer: ItemStateAssistRotate)
void renhdrum_ct_pointer(int player, int state);  // (player 0 or 1: whose cursor)
