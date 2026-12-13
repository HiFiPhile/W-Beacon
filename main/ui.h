#pragma once
#include "config.h"

void ui_start(void);
/* Request the UI task to re-apply display settings from g_cfg */
void ui_request_reconfigure(void);
