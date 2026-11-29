/*
 * Copyright 2013, Tan Chee Eng (@tan-ce)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#ifndef _PTS_H_
#define _PTS_H_
#include <signal.h>
#include <stddef.h>
#include <termios.h>

struct tty_state {
    int master, terminal, input, output, signal_fd;
    int raw, mask_saved;
    struct termios saved_term;
    sigset_t saved_mask;
};

/* Initialize the slave before the daemon can start the command. */
int pts_open(char *slave_name, size_t size, int terminal, int pump_input);
int tty_prepare(struct tty_state *tty, int master, int terminal,
                int pump_input, int output);
/* Returns zero on completion, a termination signal, or -1 on I/O error. */
int tty_pump(struct tty_state *tty, int socketfd);
void tty_cleanup(struct tty_state *tty);
#endif
