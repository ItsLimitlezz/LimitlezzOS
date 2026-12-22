#include "ui_debug.h"
#include "../services/debug_trace.h"
__attribute__((weak)) int lz_dbg_fps(void){return -1;}
__attribute__((weak)) int lz_dbg_free_heap_kb(void){return -1;}
static int w(lv_obj_t*o,lz_dbg_text_fn fn,void*c){int n=0;if(lv_obj_has_flag(o,LV_OBJ_FLAG_HIDDEN))return 0;if(lv_obj_check_type(o,&lv_label_class)&&lv_obj_is_visible(o)&&lv_label_get_text(o)[0]){lv_area_t a;lv_obj_get_coords(o,&a);char b[64];lv_snprintf(b,64,"%s",lv_label_get_text(o));for(char*p=b;*p;p++)if((unsigned char)*p<32)*p=' ';if(fn)fn(c,a.x1,a.y1,lv_area_get_width(&a),lv_area_get_height(&a),b);n++;}for(uint32_t i=0;i<lv_obj_get_child_cnt(o);i++)n+=w(lv_obj_get_child(o,i),fn,c);return n;}
int lz_dbg_walk_texts(lz_dbg_text_fn fn,void*c){return w(lz_ui_root(),fn,c)+w(lv_layer_top(),fn,c);}
int lz_dbg_screen_dump(void){return 0;}
void lz_dbg_hud_set(bool on){(void)on;} bool lz_dbg_hud_on(void){return false;}
void lz_dbg_describe_point(int x,int y,char*o,size_t c){lv_snprintf(o,c,"?");}
