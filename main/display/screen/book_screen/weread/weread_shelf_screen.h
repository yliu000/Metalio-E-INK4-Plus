#pragma once

#include "lvgl.h"
#include "shelf_model.h"

#include <memory>

/**
 * @brief 创建微信读书书架页，并使用默认 WeReadShelfModel 作为数据源。
 * @return 新创建的 LVGL screen 对象；调用方负责将其加载为当前页面。
 * @note 必须在 UI/LVGL 线程调用；模型加载由页面内部的 FreeRTOS worker 执行。
 */
lv_obj_t* CreateWeReadShelfScreen();

/**
 * @brief 使用调用者提供的 IShelfModel 创建微信读书书架页。
 * @param model 页面持有的数据源；Load 在后台 worker 中调用，加载完成后供 view 读取。
 * @return 新创建的 LVGL screen 对象；调用方负责将其加载为当前页面。
 * @note 必须在 UI/LVGL 线程调用；不得在 worker 中创建此 screen。
 */
lv_obj_t* CreateWeReadShelfScreen(std::shared_ptr<reader::weread::ui::IShelfModel> model);
