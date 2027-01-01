#pragma once
#include "mos_net.h"

/* Caller serializes access. Only names cross the service boundary. */
void mos_net_creds_list(mos_net_wifi_saved_t* out);
bool mos_net_creds_get(const char* name, char password[65]);
bool mos_net_creds_promote(const char* name, const char* password);
bool mos_net_creds_remove(const char* name);
