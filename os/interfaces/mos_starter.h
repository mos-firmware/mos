#pragma once
/* Starter apps: install the packages embedded in the firmware on first boot.
 * Called once from app_main after the runtime is up; no-op when the card is
 * missing, apps are already installed, or the marker file exists. */
void mos_starter_install(void);
