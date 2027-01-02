#pragma once

#include "lvgl.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

extern const lv_image_dsc_t g3k_wx_icon_sun_sm;
extern const lv_image_dsc_t g3k_wx_icon_sun_lg;
extern const lv_image_dsc_t g3k_wx_icon_moon_sm;
extern const lv_image_dsc_t g3k_wx_icon_moon_lg;
extern const lv_image_dsc_t g3k_wx_icon_partly_cloudy_sm;
extern const lv_image_dsc_t g3k_wx_icon_partly_cloudy_lg;
extern const lv_image_dsc_t g3k_wx_icon_partly_cloudy_night_sm;
extern const lv_image_dsc_t g3k_wx_icon_partly_cloudy_night_lg;
extern const lv_image_dsc_t g3k_wx_icon_cloud_sm;
extern const lv_image_dsc_t g3k_wx_icon_cloud_lg;
extern const lv_image_dsc_t g3k_wx_icon_fog_sm;
extern const lv_image_dsc_t g3k_wx_icon_fog_lg;
extern const lv_image_dsc_t g3k_wx_icon_drizzle_sm;
extern const lv_image_dsc_t g3k_wx_icon_drizzle_lg;
extern const lv_image_dsc_t g3k_wx_icon_rain_sm;
extern const lv_image_dsc_t g3k_wx_icon_rain_lg;
extern const lv_image_dsc_t g3k_wx_icon_snow_sm;
extern const lv_image_dsc_t g3k_wx_icon_snow_lg;
extern const lv_image_dsc_t g3k_wx_icon_storm_sm;
extern const lv_image_dsc_t g3k_wx_icon_storm_lg;

const lv_image_dsc_t *g3k_wx_icon_for_wmo(int wmo_code, bool night, bool large);

#ifdef __cplusplus
}
#endif
