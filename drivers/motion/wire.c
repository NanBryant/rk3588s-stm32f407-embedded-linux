// SPDX-License-Identifier: GPL-2.0
/* Compile the MCU's exact wire codec as a private Kbuild translation unit.
 * Keep all generated objects in this external module directory.
 */
#include "../../common/uart_frame.c"
#include "../../common/motion_protocol.c"
