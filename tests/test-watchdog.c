// SPDX-License-Identifier: GPL-3.0-or-later
#include "watchdog.h"
#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    struct watchdog w;
    assert(watchdog_init(&w));
    for(unsigned i=0;i<3;i++) {
        struct pollfd p={.fd=w.ping,.events=POLLIN};
        assert(poll(&p,1,1500)==1);
        watchdog_ack(&w);
    }
    watchdog_close(&w);
    pid_t child=fork();
    assert(child>=0);
    if(child==0) {
        assert(watchdog_init(&w));
        // No reactor ack: independent watchdog must close the process.
        assert(poll(NULL,0,5000)==0);
        _exit(99);
    }
    int status=0;
    assert(waitpid(child,&status,0)==child);
    assert(WIFEXITED(status) && WEXITSTATUS(status)==70);
    puts("independent watchdog normal/stalled reactor assertions passed");
}
