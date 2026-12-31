#ifndef DAB_RECEIVE_RECEIVER_SESSION_H
#define DAB_RECEIVE_RECEIVER_SESSION_H

#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
#include "dab/hal/sdrplay_device.h"
int dab_receiver_session_run_embedded(int argc, char **argv, dab_sdrplay_antenna_t antenna);
#else
int dab_receiver_session_run(int argc, char **argv);
#endif
void dab_receiver_session_reset_stop(void);
void dab_receiver_session_request_stop(void);

#endif
