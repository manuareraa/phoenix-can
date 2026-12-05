/*
 * Phoenix CAN front end. SPDX-License-Identifier: Apache-2.0
 */
#ifndef PHOENIX_FE_H
#define PHOENIX_FE_H
#include "phoenix_shm.h"
extern unsigned ph_fe_dev_mode;   /* mode of /dev/canN/{rx0,tx0}, default 0660 (phoenix-fe -m) */
int fe_run(struct ph_shm *s, unsigned unit, int quiet);   /* serves /dev/canN/{rx0,tx0}; does not return unless it fails */
#endif
