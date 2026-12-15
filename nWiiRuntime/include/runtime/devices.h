#pragma once
#include "runtime/ios_device.h"
#include <memory>

namespace nwii::runtime::devices {

std::unique_ptr<IDevice> create_di_device();
std::unique_ptr<IDevice> create_fs_device();
std::unique_ptr<IDevice> create_stm_device();
std::unique_ptr<IDevice> create_usb_device();
std::unique_ptr<IDevice> create_es_device();
std::unique_ptr<IDevice> create_kd_request_device();
std::unique_ptr<IDevice> create_kd_time_device();

uint64_t disc_title_id();
std::string title_data_path(uint32_t title_high, uint32_t title_low);

void register_all();

} 
