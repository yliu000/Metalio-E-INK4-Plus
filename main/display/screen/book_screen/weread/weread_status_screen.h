#pragma once

#include <lvgl.h>

/** 创建入口状态页，在后台检查本地会话后切换到登录页或书架。 */
lv_obj_t* CreateWeReadStatusScreen();
