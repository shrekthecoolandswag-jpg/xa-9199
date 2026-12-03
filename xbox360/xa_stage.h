/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Bring-up switch for kernel 9199: how far startup goes. Change this one number, push,
 * and test. Raise it until the console hangs: the hang is in the step that was just added.
 *
 *   1  start() returns at once (tests only that the XEX loads)
 *   2  + resolve imports, check kernel/XAM code and data
 *   3  + create the driver thread (it only sleeps)
 *   4  + link the class driver into Usbd's list (from Usbd's DPC)
 *   5  + the thread runs: XInput setup (XAM thread, bind callback) but NO hooks, firmware load
 *   6  everything, including the three function hooks
 */
#pragma once
#ifndef XA_STAGE
#define XA_STAGE 4.
#endif
