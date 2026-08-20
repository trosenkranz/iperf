/*
 * iperf, Copyright (c) 2014-2023 The Regents of the University of
 * California, through Lawrence Berkeley National Laboratory (subject
 * to receipt of any required approvals from the U.S. Dept. of
 * Energy).  All rights reserved.
 *
 * If you have questions about your rights to use or distribute this
 * software, please contact Berkeley Lab's Technology Transfer
 * Department at TTD@lbl.gov.
 *
 * NOTICE.  This software is owned by the U.S. Department of Energy.
 * As such, the U.S. Government has been granted for itself and others
 * acting on its behalf a paid-up, nonexclusive, irrevocable,
 * worldwide license in the Software to reproduce, prepare derivative
 * works, and perform publicly and display publicly.  Beginning five
 * (5) years after the date permission to assert copyright is obtained
 * from the U.S. Department of Energy, and subject to any subsequent
 * five (5) year renewals, the U.S. Government is granted for itself
 * and others acting on its behalf a paid-up, nonexclusive,
 * irrevocable, worldwide license in the Software to reproduce,
 * prepare derivative works, distribute copies to the public, perform
 * publicly and display publicly, and to permit others to do so.
 *
 * This code is distributed under a BSD style license, see the LICENSE
 * file for complete information.
 */
/* iperf_server_api.c: Functions to be used by an iperf server
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <errno.h>
#include <unistd.h>
#include <assert.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <stdint.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>

#include "iperf.h"
#include "iperf_api.h"
#include "iperf_udp.h"
#include "iperf_tcp.h"
#include "iperf_util.h"
#include "timer.h"
#include "iperf_time.h"
#include "net.h"
#include "units.h"
#include "iperf_util.h"
#include "iperf_locale.h"

#if defined(HAVE_TCP_CONGESTION)
#if !defined(TCP_CA_NAME_MAX)
#define TCP_CA_NAME_MAX 16
#endif /* TCP_CA_NAME_MAX */
#endif /* HAVE_TCP_CONGESTION */

void *
iperf_server_worker_run(void *s) {
    struct iperf_stream *sp = (struct iperf_stream *) s;
    struct iperf_test *test = sp->test;

    /* Blocking signal to make sure that signal will be handled by main thread */
    sigset_t set;
    sigemptyset(&set);
#ifdef SIGTERM
    sigaddset(&set, SIGTERM);
#endif
#ifdef SIGHUP
    sigaddset(&set, SIGHUP);
#endif
#ifdef SIGINT
    sigaddset(&set, SIGINT);
#endif
    if (pthread_sigmask(SIG_BLOCK, &set, NULL) != 0) {
	    i_errno = IEPTHREADSIGMASK;
	    goto cleanup_and_fail;
    }

    /* Allow this thread to be cancelled even if it's in a syscall */
    pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, NULL);
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);

    while (! (test->done) && ! (sp->done)) {
        if (sp->sender) {
            if (iperf_send_mt(sp) < 0) {
                goto cleanup_and_fail;
            }
        }
        else {
            if (iperf_recv_mt(sp) < 0) {
                goto cleanup_and_fail;
            }
        }
    }
    return NULL;

  cleanup_and_fail:
    return NULL;
}

int
iperf_server_listen(struct iperf_test *test)
{
    int s;

    if (test->one_way) {
	/*
	 * One-way mode has no TCP control connection.  The single
	 * UDP socket receives the INIT datagrams announcing the test
	 * and then serves as the data socket of the single stream
	 * (see iperf_one_way_server()).
	 */
      retry_udp:
	if ((s = netannounce(test->settings->domain, Pudp, test->bind_address, test->bind_dev, test->server_port)) < 0) {
	    if (errno == EAFNOSUPPORT && (test->settings->domain == AF_INET6 || test->settings->domain == AF_UNSPEC)) {
		warning("this system does not seem to support IPv6 - trying IPv4");
		test->settings->domain = AF_INET;
		goto retry_udp;
	    } else {
		i_errno = IELISTEN;
		return -1;
	    }
	}
	test->prot_listener = s;
    } else {
    retry:
    if((test->listener = netannounce(test->settings->domain, Ptcp, test->bind_address, test->bind_dev, test->server_port)) < 0) {
	if (errno == EAFNOSUPPORT && (test->settings->domain == AF_INET6 || test->settings->domain == AF_UNSPEC)) {
	    /* If we get "Address family not supported by protocol", that
	    ** probably means we were compiled with IPv6 but the running
	    ** kernel does not actually do IPv6.  This is not too unusual,
	    ** v6 support is and perhaps always will be spotty.
	    */
	    warning("this system does not seem to support IPv6 - trying IPv4");
	    test->settings->domain = AF_INET;
	    goto retry;
	} else {
	    i_errno = IELISTEN;
	    return -1;
	}
    }
    }

    if (!test->json_output) {
        if (test->server_last_run_rc != 2)
            test->server_test_number +=1;
        if (test->debug || test->server_last_run_rc != 2) {
	    iperf_printf(test, "-----------------------------------------------------------\n");
	    iperf_printf(test, "Server listening on %d (test #%d)\n", test->server_port, test->server_test_number);
	    iperf_printf(test, "-----------------------------------------------------------\n");
	    if (test->forceflush)
	        iflush(test);
        }
    }

    FD_ZERO(&test->read_set);
    FD_ZERO(&test->write_set);
    s = test->one_way ? test->prot_listener : test->listener;
    FD_SET(s, &test->read_set);
    if (s > test->max_fd) test->max_fd = s;

    return 0;
}

int
iperf_accept(struct iperf_test *test)
{
    int s;
    int ret = -1;
    signed char rbuf = ACCESS_DENIED;
    socklen_t len;
    struct sockaddr_storage addr;

    len = sizeof(addr);
    if ((s = accept(test->listener, (struct sockaddr *) &addr, &len)) < 0) {
        i_errno = IEACCEPT;
        return ret;
    }

    if (test->ctrl_sck == -1) {
        /* Server free, accept new client */
        test->ctrl_sck = s;
        // set TCP_NODELAY for lower latency on control messages
        int flag = 1;
        if (setsockopt(test->ctrl_sck, IPPROTO_TCP, TCP_NODELAY, (char *) &flag, sizeof(int))) {
            i_errno = IESETNODELAY;
            goto error_handling;
        }

#if defined(HAVE_TCP_USER_TIMEOUT)
        int opt;
        if ((opt = test->settings->snd_timeout)) {
            if (setsockopt(s, IPPROTO_TCP, TCP_USER_TIMEOUT, &opt, sizeof(opt)) < 0) {
                i_errno = IESETUSERTIMEOUT;
                goto error_handling;
            }
        }
#endif /* HAVE_TCP_USER_TIMEOUT */

#if defined (HAVE_TCP_KEEPALIVE)
        // Set Control Connection TCP Keepalive (especially useful for long UDP test sessions)
        if (iperf_set_control_keepalive(test) < 0)
            return -1;
#endif //HAVE_TCP_KEEPALIVE

        if (Nread(test->ctrl_sck, test->cookie, COOKIE_SIZE, Ptcp) != COOKIE_SIZE) {
            /*
             * Note this error covers both the case of a system error
             * or the inability to read the correct amount of data
             * (i.e. timed out).
             */
            i_errno = IERECVCOOKIE;
            goto error_handling;
        }
        FD_SET(test->ctrl_sck, &test->read_set);
        if (test->ctrl_sck > test->max_fd) test->max_fd = test->ctrl_sck;

        if (iperf_set_send_state(test, PARAM_EXCHANGE) != 0)
            goto error_handling;
        if (iperf_exchange_parameters(test) < 0)
            goto error_handling;
        if (test->server_affinity != -1) {
            if (iperf_setaffinity(test, test->server_affinity) != 0)
                goto error_handling;
        }
        if (test->on_connect)
            test->on_connect(test);
    } else {
        /*
         * Don't try to read from the socket.  It could block an ongoing test.
         * Just send ACCESS_DENIED.
         * Also, if sending failed, don't return an error, as the request is not related
         * to the ongoing test, and returning an error will terminate the test.
         */
        if (Nwrite(s, (char*) &rbuf, sizeof(rbuf), Ptcp) < 0) {
            if (test->debug)
                printf("failed to send ACCESS_DENIED to an unsolicited connection request during active test\n");
        } else {
            if (test->debug)
                printf("successfully sent ACCESS_DENIED to an unsolicited connection request during active test\n");
        }
        close(s);
    }
    return 0;
    error_handling:
        return ret;
}


/**************************************************************************/
int
iperf_handle_message_server(struct iperf_test *test)
{
    int rval;
    struct iperf_stream *sp;

    if (test->debug_level >= DEBUG_LEVEL_INFO) {
        iperf_printf(test, "Reading new State from the Client - current state is %d-%s\n", test->state, state_to_text(test->state));
    }

    // XXX: Need to rethink how this behaves to fit API
    if ((rval = Nread(test->ctrl_sck, (char*) &test->state, sizeof(signed char), Ptcp)) <= 0) {
        if (rval == 0) {
            iperf_err(test, "the client has unexpectedly closed the connection");
            i_errno = IECTRLCLOSE;
            iperf_set_test_state(test, IPERF_DONE);
            return 0;
        } else {
            i_errno = IERECVMESSAGE;
            return -1;
        }
    }

    if (test->debug_level >= DEBUG_LEVEL_INFO) {
        iperf_printf(test, "State change: server received and changed State to %d-%s\n", test->state, state_to_text(test->state));
    }

    switch(test->state) {
        case TEST_START:
            break;
        case TEST_END:
            test->done = 1;
            cpu_util(test->cpu_util);
            test->stats_callback(test);
            SLIST_FOREACH(sp, &test->streams, streams) {
                FD_CLR(sp->socket, &test->read_set);
                FD_CLR(sp->socket, &test->write_set);
                close(sp->socket);
            }
            test->reporter_callback(test);
            if (iperf_set_send_state(test, EXCHANGE_RESULTS) != 0)
                return -1;
            if (iperf_exchange_results(test) < 0)
                return -1;
            if (iperf_set_send_state(test, DISPLAY_RESULTS) != 0)
                return -1;
            if (test->on_test_finish)
                test->on_test_finish(test);
            break;
        case IPERF_DONE:
            break;
        case CLIENT_TERMINATE:
            i_errno = IECLIENTTERM;

	    // Temporarily be in DISPLAY_RESULTS phase so we can get
	    // ending summary statistics.
	    signed char oldstate = test->state;
	    cpu_util(test->cpu_util);
	    test->state = DISPLAY_RESULTS;
	    test->reporter_callback(test);
	    test->state = oldstate;

            // XXX: Remove this line below!
	    iperf_err(test, "the client has terminated");
            SLIST_FOREACH(sp, &test->streams, streams) {
                FD_CLR(sp->socket, &test->read_set);
                FD_CLR(sp->socket, &test->write_set);
                close(sp->socket);
            }
            iperf_set_test_state(test, IPERF_DONE);
            break;
        default:
            i_errno = IEMESSAGE;
            return -1;
    }

    return 0;
}

static void
server_timer_proc(TimerClientData client_data, struct iperf_time *nowP)
{
    struct iperf_test *test = client_data.p;
    struct iperf_stream *sp;
    int32_t err;

    test->timer = NULL;
    if (test->done)
        return;
    test->done = 1;
    iperf_err(test, "error - server test duration expired - test is terminated by the server");
    if (iperf_set_send_state(test, SERVER_ERROR) == 0) {
        i_errno = IESERVERTESTDURATIONEXPIRED;
        err = htonl(i_errno);
        if (Nwrite(test->ctrl_sck, (char*) &err, sizeof(err), Ptcp) == sizeof(err)) {
            err = 0;
            Nwrite(test->ctrl_sck, (char*) &err, sizeof(err), Ptcp);
        };
    }
    /* Free streams */
    while (!SLIST_EMPTY(&test->streams)) {
        sp = SLIST_FIRST(&test->streams);
        if (sp->socket != -1) {
            SLIST_REMOVE_HEAD(&test->streams, streams);
            close(sp->socket);
            sp->socket = -1;
            iperf_free_stream(sp);
        }
    }
    close(test->ctrl_sck);
    test->ctrl_sck = -1;
}

static void
server_stats_timer_proc(TimerClientData client_data, struct iperf_time *nowP)
{
    struct iperf_test *test = client_data.p;

    if (test->done)
        return;
    if (test->stats_callback)
	test->stats_callback(test);
}

static void
server_reporter_timer_proc(TimerClientData client_data, struct iperf_time *nowP)
{
    struct iperf_test *test = client_data.p;

    if (test->done)
        return;
    if (test->reporter_callback)
	test->reporter_callback(test);
}

static int
create_server_timers(struct iperf_test * test)
{
    struct iperf_time now;
    TimerClientData cd;
    int max_rtt = 4; /* seconds */
    int state_transitions = 10; /* number of state transitions in iperf3 */
    int grace_period = max_rtt * state_transitions;

    if (iperf_time_now(&now) < 0) {
	i_errno = IEINITTEST;
	return -1;
    }
    cd.p = test;
    test->timer = test->stats_timer = test->reporter_timer = NULL;
    if (test->duration != 0 ) {
        test->done = 0;
        test->timer = tmr_create(&now, server_timer_proc, cd, (test->duration + test->omit + grace_period) * SEC_TO_US, 0);
        if (test->timer == NULL) {
            i_errno = IEINITTEST;
            return -1;
        }
    }

    test->stats_timer = test->reporter_timer = NULL;
    if (test->stats_interval != 0) {
        test->stats_timer = tmr_create(&now, server_stats_timer_proc, cd, test->stats_interval * SEC_TO_US, 1);
        if (test->stats_timer == NULL) {
            i_errno = IEINITTEST;
            return -1;
	}
    }
    if (test->reporter_interval != 0) {
        test->reporter_timer = tmr_create(&now, server_reporter_timer_proc, cd, test->reporter_interval * SEC_TO_US, 1);
        if (test->reporter_timer == NULL) {
            i_errno = IEINITTEST;
            return -1;
	}
    }
    return 0;
}

static void
server_omit_timer_proc(TimerClientData client_data, struct iperf_time *nowP)
{
    struct iperf_test *test = client_data.p;

    test->omit_timer = NULL;
    test->omitting = 0;
    iperf_reset_stats(test);
    if (test->verbose && !test->json_output && test->reporter_interval == 0)
	iperf_printf(test, "%s", report_omit_done);

    /* Reset the timers. */
    if (test->stats_timer != NULL)
	tmr_reset(nowP, test->stats_timer);
    if (test->reporter_timer != NULL)
	tmr_reset(nowP, test->reporter_timer);
}

static int
create_server_omit_timer(struct iperf_test * test)
{
    struct iperf_time now;
    TimerClientData cd;

    if (test->omit == 0) {
	test->omit_timer = NULL;
	test->omitting = 0;
    } else {
	if (iperf_time_now(&now) < 0) {
	    i_errno = IEINITTEST;
	    return -1;
	}
	test->omitting = 1;
	cd.p = test;
	test->omit_timer = tmr_create(&now, server_omit_timer_proc, cd, test->omit * SEC_TO_US, 0);
	if (test->omit_timer == NULL) {
	    i_errno = IEINITTEST;
	    return -1;
	}
    }

    return 0;
}

static void
cleanup_server(struct iperf_test *test)
{
    struct iperf_stream *sp;
    int32_t err;

    /* Try to send the error code to the client*/
    if (i_errno != IENONE && test->ctrl_sck != -1) {
        if (iperf_set_send_state(test, SERVER_ERROR) == 0) {
            err = htonl(i_errno);
            if (Nwrite(test->ctrl_sck, (char*) &err, sizeof(err), Ptcp) >= 0) {
                err = htonl(errno);
                Nwrite(test->ctrl_sck, (char*) &err, sizeof(err), Ptcp);
            }
        }
    }

    /* Cancel outstanding threads */
    int i_errno_save = i_errno;
    SLIST_FOREACH(sp, &test->streams, streams) {
        int rc;
        sp->done = 1;
        if (sp->thread_created == 1) {
            rc = pthread_cancel(sp->thr);
            if (rc != 0 && rc != ESRCH) {
                i_errno = IEPTHREADCANCEL;
                errno = rc;
                iperf_err(test, "cleanup_server in pthread_cancel - %s", iperf_strerror(i_errno));
            }
            rc = pthread_join(sp->thr, NULL);
            if (rc != 0 && rc != ESRCH) {
                i_errno = IEPTHREADJOIN;
                errno = rc;
                iperf_err(test, "cleanup_server in pthread_join - %s", iperf_strerror(i_errno));
            }
            if (test->debug_level >= DEBUG_LEVEL_INFO) {
                iperf_printf(test, "Thread FD %d stopped\n", sp->socket);
            }
            sp->thread_created = 0;
        }
    }
    i_errno = i_errno_save;

    if (test->debug_level >= DEBUG_LEVEL_INFO) {
        iperf_printf(test, "All threads stopped\n");
    }

    /* Close open streams */
    SLIST_FOREACH(sp, &test->streams, streams) {
	if (sp->socket > -1) {
            FD_CLR(sp->socket, &test->read_set);
            FD_CLR(sp->socket, &test->write_set);
            close(sp->socket);
            sp->socket = -1;
	}
    }

    /* Close open test sockets */
    if (test->ctrl_sck > -1) {
        // Make sure all control messages (especially error messages) are received by the client before the socket is closed
        iperf_sync_close_socket(test->ctrl_sck);
        test->ctrl_sck = -1;
    }
    if (test->listener > -1) {
	close(test->listener);
        test->listener = -1;
    }
    if (test->prot_listener > -1) {     // May remain open if create socket failed
	close(test->prot_listener);
        test->prot_listener = -1;
    }

    /* Cancel any remaining timers. */
    if (test->stats_timer != NULL) {
	tmr_cancel(test->stats_timer);
	test->stats_timer = NULL;
    }
    if (test->reporter_timer != NULL) {
	tmr_cancel(test->reporter_timer);
	test->reporter_timer = NULL;
    }
    if (test->omit_timer != NULL) {
	tmr_cancel(test->omit_timer);
	test->omit_timer = NULL;
    }
    if (test->congestion_used != NULL) {
        free(test->congestion_used);
	test->congestion_used = NULL;
    }
    if (test->timer != NULL) {
        tmr_cancel(test->timer);
        test->timer = NULL;
    }
}


/*
 * one_way_parse_control - parse a one-way control datagram (see
 * the ONEWAY_* definitions in iperf.h).  On success returns 0 and
 * fills *type and *cookie, plus *json and *json_len for INIT
 * datagrams.  Returns -1 if the datagram is not a valid one-way
 * control datagram.
 */
static int
one_way_parse_control(char *buf, size_t len, uint8_t *type, char **cookie, uint32_t *json_len, char **json)
{
    uint32_t magic;
    uint32_t u32;

    if (len < ONEWAY_HDR_SIZE)
	return -1;
    memcpy(&magic, buf, sizeof(magic));
    if (magic != htonl(ONEWAY_MAGIC))
	return -1;
    if ((uint8_t) buf[4] != ONEWAY_VERSION)
	return -1;
    *type = (uint8_t) buf[5];
    if ((uint8_t) buf[7] != COOKIE_SIZE || len < ONEWAY_HDR_SIZE + COOKIE_SIZE)
	return -1;
    *cookie = buf + ONEWAY_HDR_SIZE;
    if (*type == ONEWAY_TYPE_INIT) {
	if (len < ONEWAY_HDR_SIZE + COOKIE_SIZE + sizeof(uint32_t))
	    return -1;
	memcpy(&u32, buf + ONEWAY_HDR_SIZE + COOKIE_SIZE, sizeof(u32));
	*json_len = ntohl(u32);
	/*
	 * Cap the JSON blob at the size the server buffers for it,
	 * and compute the remaining bound without overflowing size_t
	 * on 32-bit builds (json_len is attacker-controlled).  len is
	 * at least ONEWAY_HDR_SIZE + COOKIE_SIZE + sizeof(uint32_t)
	 * here, so the subtraction cannot underflow.
	 */
	if (*json_len < 2 || *json_len > MAX_PARAMS_JSON_STRING
	    || *json_len > len - ONEWAY_HDR_SIZE - COOKIE_SIZE - sizeof(uint32_t))
	    return -1;
	*json = buf + ONEWAY_HDR_SIZE + COOKIE_SIZE + sizeof(uint32_t);
	if ((*json)[*json_len - 1] != '\0')    /* the JSON blob must be NUL-terminated */
	    return -1;
    } else if (*type != ONEWAY_TYPE_END) {
	return -1;
    }
    return 0;
}

/*
 * iperf_one_way_server - run a single one-way (--one-way) test on
 * the server side.  One-way mode assumes a strictly unidirectional
 * path from the client: there is no TCP control connection and no
 * feedback of any kind.
 *
 * The test parameters arrive in a burst of INIT datagrams (the
 * server takes the first valid one and ignores the duplicates),
 * the waiting UDP socket becomes the connected data socket of the
 * single receiving stream, and the data stream is received until
 * an END datagram arrives or no data datagram has been received
 * for ONEWAY_IDLE_TIMEOUT_USECS.  The test report (throughput,
 * lost/total datagrams, jitter) is printed locally; only the
 * client can print send-side statistics.
 */
static int
iperf_one_way_server(struct iperf_test *test)
{
    /*
     * An INIT datagram is at most as large as the parameter blob
     * the control connection accepts, plus the control header.
     */
    char buf[MAX_PARAMS_JSON_STRING + ONEWAY_HDR_SIZE + COOKIE_SIZE + sizeof(uint32_t)];
    char hdr[ONEWAY_HDR_SIZE + COOKIE_SIZE];
    struct sockaddr_storage sa_peer;
    socklen_t sa_len;
    struct iperf_stream *sp;
    struct iperf_time now, last_data_time, diff_time;
    struct timeval *timeout;
    struct timeval used_timeout;
    fd_set read_set;
    uint32_t magic;
    uint32_t json_len;
    uint8_t type;
    char *cookie, *json;
    int64_t timeout_us;
    int s, result, sz, drained;
    int timers_running = 0;

    /*
     * Wait for a valid INIT datagram announcing a test.  Malformed
     * datagrams are ignored.  If an idle timeout is configured, the
     * server forces a restart exactly like a normal server that
     * never sees a connection request.
     */
    for (;;) {
	FD_ZERO(&read_set);
	FD_SET(test->prot_listener, &read_set);
	timeout = NULL;
	if (test->settings->idle_timeout > 0) {
	    used_timeout.tv_sec = test->settings->idle_timeout;
	    used_timeout.tv_usec = 0;
	    timeout = &used_timeout;
	}
	result = select(test->prot_listener + 1, &read_set, NULL, NULL, timeout);
	if (result < 0 && errno != EINTR) {
	    i_errno = IESELECT;
	    return -1;
	}
	if (result < 0)		/* EINTR: back to select(), not a blocking recvfrom() */
	    continue;
	if (result == 0) {
	    test->server_forced_idle_restarts_count += 1;
	    if (test->debug)
		printf("Server restart (#%d) in idle state as no connection request was received for %d sec\n",
		       test->server_forced_idle_restarts_count, test->settings->idle_timeout);
	    /*
	     * Mirror the normal server's forced idle restart: return 2
	     * so main.c treats it as a clean restart (one-off servers
	     * exit successfully) instead of printing an error.
	     */
	    cleanup_server(test);
	    if (iperf_get_test_one_off(test)) {
		if (test->debug)
		    printf("No connection request was received for %d sec in one-off mode; exiting.\n",
			   test->settings->idle_timeout);
		exit(0);
	    }
	    return 2;
	}
	sa_len = sizeof(sa_peer);
	sz = recvfrom(test->prot_listener, buf, sizeof(buf), 0, (struct sockaddr *) &sa_peer, &sa_len);
	if (sz < 0) {
	    if (errno == EINTR)
		continue;
	    i_errno = IERECVMESSAGE;
	    return -1;
	}
	if (one_way_parse_control(buf, sz, &type, &cookie, &json_len, &json) < 0 || type != ONEWAY_TYPE_INIT)
	    continue;
	if (test->debug)
	    printf("one-way: INIT datagram received (%d bytes) on socket %d\n", sz, test->prot_listener);
	break;
    }

    /* Apply the announced test parameters. */
    memcpy(test->cookie, cookie, COOKIE_SIZE);
    if (iperf_json_to_parameters(test, json) < 0)
	return -1;
    /* A one-way server only ever receives. */
    if (test->mode != RECEIVER) {
	errarg = "reverse/bidirectional parameters";
	i_errno = IEONEWAYINCOMPAT;
	return -1;
    }

    /*
     * Turn the waiting UDP socket into the connected data socket of
     * the single stream, mirroring iperf_udp_accept() minus the
     * accept reply (which the client could never receive) and the
     * replacement listener (the next test announces a fresh socket
     * in iperf_server_listen()).
     */
    s = test->prot_listener;
    test->prot_listener = -1;
    if (connect(s, (struct sockaddr *) &sa_peer, sa_len) < 0) {
	close(s);		/* no longer reachable through cleanup_server() */
	i_errno = IESTREAMACCEPT;
	return -1;
    }

    /* Check and set socket buffer sizes */
    result = iperf_udp_buffercheck(test, s);
    if (result < 0)	/* error */
	goto err_close_s;
    /*
     * If the socket buffer was too small, but it was the default
     * size, then try explicitly setting it to something larger.
     */
    if (result > 0) {
	if (test->settings->socket_bufsize == 0) {
            char str[WARN_STR_LEN];
	    int bufsize = test->settings->blksize + UDP_BUFFER_EXTRA;
	    snprintf(str, sizeof(str), "Increasing socket buffer size to %d",
	             bufsize);
	    warning(str);
	    test->settings->socket_bufsize = bufsize;
	    result = iperf_udp_buffercheck(test, s);
	    if (result < 0)
		goto err_close_s;
	}
    }

    if (test->settings->gso)
        iperf_udp_gso(test, s);
    if (test->settings->gro)
        iperf_udp_gro(test, s);

    /* apply other common socket options */
    if (iperf_common_sockopts(test, s) < 0)
        goto err_close_s;

    if ((sp = iperf_new_stream(test, s, 0)) == NULL)    /* receiving stream */
	return -1;

    if (s > test->max_fd) test->max_fd = s;

    if (test->on_new_stream)
        test->on_new_stream(sp);

    /* Begin calculating CPU utilization */
    cpu_util(NULL);

    /*
     * Drive the state machine locally: there is no control
     * connection to exchange TEST_START/TEST_RUNNING states on.
     * TEST_RUNNING is entered immediately so that data datagrams
     * are accounted for from the very first one (iperf_udp_recv()
     * only counts in TEST_RUNNING); the test clocks and interval
     * timers are started when the first data datagram actually
     * arrives, so that the report covers the data phase and not
     * the INIT burst that precedes it.
     */
    iperf_set_test_state(test, TEST_RUNNING);

    /*
     * Receive the data stream.  Everything currently queued on
     * the socket is drained first, so that select() is only needed
     * while waiting for new datagrams.  Each datagram is inspected
     * (MSG_PEEK) before it is handed to the receive path: a
     * datagram counts as a control datagram only if magic and
     * version match (and, to belong to this test, the cookie
     * matches too).  A data datagram would have to begin with the
     * magic value and the right version, and carry the current
     * random 36-character UUID cookie, to be misclassified; the
     * chance of that happening by accident is negligible.
     */
    iperf_time_now(&last_data_time);
    for (;;) {
	drained = 0;
	for (;;) {
	    sz = recv(sp->socket, hdr, sizeof(hdr), MSG_PEEK | MSG_DONTWAIT);
	    if (sz < 0)
		break;
	    /*
	     * Bound the number of datagrams drained before the
	     * timers run, so a sustained flood cannot starve the
	     * stats/reporter intervals and the duration watchdog;
	     * the queued remainder is drained after the timers ran.
	     */
	    if (++drained >= ONEWAY_DRAIN_BURST)
		break;
	    memcpy(&magic, hdr, sizeof(magic));
	    if (sz == (int) sizeof(hdr) && magic == htonl(ONEWAY_MAGIC) && (uint8_t) hdr[4] == ONEWAY_VERSION) {
		int is_end = (uint8_t) hdr[5] == ONEWAY_TYPE_END &&
			     memcmp(hdr + ONEWAY_HDR_SIZE, test->cookie, COOKIE_SIZE) == 0;

		/* A control datagram (ours or a foreign one): drop it. */
		if (test->debug)
		    printf("one-way: dropping %s datagram\n", is_end ? "END" : "control");
		if (recv(sp->socket, buf, sizeof(buf), 0) < 0) {
		    i_errno = IERECVMESSAGE;
		    return -1;
		}
		if (is_end)
		    goto test_done;
		continue;
	    }

		/* A data datagram: start the clocks on the first one. */
	    if (!timers_running) {
		if (iperf_init_test(test) < 0)
		    return -1;
		if (create_server_timers(test) < 0)
		    return -1;
		if (create_server_omit_timer(test) < 0)
		    return -1;
		timers_running = 1;
	    }

		/* Hand the datagram to the regular receive path. */
	    if (iperf_recv_mt(sp) < 0) {
		i_errno = IESTREAMREAD;
		return -1;
	    }
	    iperf_time_now(&last_data_time);
	}

	/* Nothing queued: run the timers, then wait for more data. */
	iperf_time_now(&now);
	tmr_run(&now);

	/*
	 * The server-side duration watchdog (create_server_timers) may
	 * have finished the test and freed the streams already.
	 */
	if (test->done)
	    break;

	/* Wait no longer than until the next timer expiry or the
	 * one-way idle timeout. */
	iperf_time_diff(&last_data_time, &now, &diff_time);
	timeout_us = ONEWAY_IDLE_TIMEOUT_USECS - iperf_time_in_usecs(&diff_time);
	timeout = tmr_timeout(&now);
	if (timeout != NULL) {
	    int64_t t = timeout->tv_sec * SEC_TO_US + timeout->tv_usec;
	    if (t < timeout_us)
		timeout_us = t;
	}
	/* No data datagram for ONEWAY_IDLE_TIMEOUT_USECS ends the test. */
	if (timeout_us <= 0)
	    break;
	used_timeout.tv_sec = timeout_us / SEC_TO_US;
	used_timeout.tv_usec = timeout_us % SEC_TO_US;

	FD_ZERO(&read_set);
	FD_SET(sp->socket, &read_set);
	result = select(sp->socket + 1, &read_set, NULL, NULL, &used_timeout);
	if (result < 0 && errno != EINTR) {
	    i_errno = IESELECT;
	    return -1;
	}
    }
  test_done:

    /*
     * Finish the test like the TEST_END handling of a normal
     * server, minus everything that talks to the control
     * connection: the full UDP report (throughput, lost/total
     * datagrams, jitter) is printed locally.  TEST_END is the
     * state in which the normal server flow prints its report.
     */
    if (!timers_running) {
	/*
	 * No data datagram was ever received, so iperf_init_test()
	 * never ran; give the report a sane zero-length window.
	 */
	iperf_time_now(&now);
	SLIST_FOREACH(sp, &test->streams, streams)
	    sp->result->start_time = sp->result->start_time_fixed = now;
    }
    test->done = 1;
    cpu_util(test->cpu_util);
    test->stats_callback(test);
    SLIST_FOREACH(sp, &test->streams, streams) {
        FD_CLR(sp->socket, &test->read_set);
        FD_CLR(sp->socket, &test->write_set);
        close(sp->socket);
    }
    iperf_set_test_state(test, TEST_END);
    test->reporter_callback(test);
    if (test->on_test_finish)
        test->on_test_finish(test);
    iperf_set_test_state(test, IPERF_DONE);
    return 0;

  err_close_s:
    close(s);
    return -1;
}


int
iperf_run_server(struct iperf_test *test)
{
    int result, s;
    int send_streams_accepted, rec_streams_accepted;
    int streams_to_send = 0, streams_to_rec = 0;
#if defined(HAVE_TCP_CONGESTION)
    int saved_errno;
#endif /* HAVE_TCP_CONGESTION */
    fd_set read_set, write_set;
    struct iperf_stream *sp;
    struct iperf_time now;
    struct iperf_time last_receive_time;
    struct iperf_time diff_time;
    struct timeval* timeout;
    struct timeval used_timeout;
    iperf_size_t last_receive_blocks;
    int flag;
    int64_t t_usecs;
    int64_t timeout_us;
    int64_t rcv_timeout_us;
    int32_t err;

    if (test->logfile) {
        if (iperf_open_logfile(test) < 0)
            return -2;
    }

    if (test->affinity != -1) {
	if (iperf_setaffinity(test, test->affinity) != 0) {
            cleanup_server(test);
	    return -2;
        }
    }

    if (test->json_output) {
	if (iperf_json_start(test) < 0) {
            cleanup_server(test);
	    return -2;
        }
    }

    if (test->json_output) {
	cJSON_AddItemToObject(test->json_start, "version", cJSON_CreateString(version));
	cJSON_AddItemToObject(test->json_start, "system_info", cJSON_CreateString(get_system_info()));
    } else if (test->verbose) {
	iperf_printf(test, "%s\n", version);
	iperf_printf(test, "%s", "");
	iperf_printf(test, "%s\n", get_system_info());
	iflush(test);
    }

    // Open socket and listen
    if (iperf_server_listen(test) < 0) {
	cleanup_server(test);
        return -2;
    }

    iperf_time_now(&last_receive_time); // Initialize last time something was received
    last_receive_blocks = 0;

    iperf_set_test_state(test, IPERF_START);
    send_streams_accepted = 0;
    rec_streams_accepted = 0;
    rcv_timeout_us = (test->settings->rcv_timeout.secs * SEC_TO_US) + test->settings->rcv_timeout.usecs;

    if (test->one_way) {
	int rc;

	/*
	 * One-way mode runs the whole test without a control
	 * connection and returns only after the test has finished;
	 * the normal select() loop below is never reached.
	 */
	rc = iperf_one_way_server(test);
	if (rc < 0) {
	    cleanup_server(test);
	    return -1;
	}
	if (rc > 0)		/* forced idle restart: already cleaned up */
	    return rc;
	if (test->json_output) {
	    if (iperf_json_finish(test) < 0)
		return -1;
	}
	iflush(test);
	cleanup_server(test);

	if (test->server_affinity != -1)
	    if (iperf_clearaffinity(test) != 0)
		return -2;

	return 0;
    }

    while (test->state != IPERF_DONE) {

    // Check if average transfer rate was exceeded (condition set in the callback routines)
	if (test->bitrate_limit_exceeded) {
        i_errno = IETOTALRATE;
        if (iperf_set_send_state(test, SERVER_ERROR) != 0) {
            cleanup_server(test);
            return -1;
        }

        err = htonl(i_errno);
        if (Nwrite(test->ctrl_sck, (char*) &err, sizeof(err), Ptcp) < 0) {
            cleanup_server(test);
            i_errno = IECTRLWRITE;
            return -1;
        }

        err = htonl(errno);
        if (Nwrite(test->ctrl_sck, (char*) &err, sizeof(err), Ptcp) < 0) {
            cleanup_server(test);
            i_errno = IECTRLWRITE;
            return -1;
        }

        cleanup_server(test);
        return -1;
	}

        memcpy(&read_set, &test->read_set, sizeof(fd_set));
        memcpy(&write_set, &test->write_set, sizeof(fd_set));

	iperf_time_now(&now);
	timeout = tmr_timeout(&now);

        // Ensure select() will timeout to allow handling error cases that require server restart
        if (test->state == IPERF_START) {       // In idle mode server may need to restart
            if (timeout == NULL && test->settings->idle_timeout > 0) {
                used_timeout.tv_sec = test->settings->idle_timeout;
                used_timeout.tv_usec = 0;
                timeout = &used_timeout;
            }
        } else if (test->mode != SENDER) {     // In non-reverse active mode server ensures data is received
            timeout_us = -1;
            if (timeout != NULL) {
                used_timeout.tv_sec = timeout->tv_sec;
                used_timeout.tv_usec = timeout->tv_usec;
                timeout_us = (timeout->tv_sec * SEC_TO_US) + timeout->tv_usec;
            }
            /* Cap the maximum select timeout at 1 second */
            if (timeout_us > SEC_TO_US) {
                timeout_us = SEC_TO_US;
            }
            if (timeout_us < 0 || timeout_us > rcv_timeout_us) {
                used_timeout.tv_sec = test->settings->rcv_timeout.secs;
                used_timeout.tv_usec = test->settings->rcv_timeout.usecs;
            }
            timeout = &used_timeout;
        }

        result = select(test->max_fd + 1, &read_set, &write_set, NULL, timeout);
        if (result < 0 && errno != EINTR) {
            cleanup_server(test);
            i_errno = IESELECT;
            return -1;
        } else if (result == 0) {
            /*
             * If nothing was received during the specified time (per
             * state) then probably something got stuck either at the
             * client, server or network, and test should be forced to
             * end.
            */
            iperf_time_now(&now);
            t_usecs = 0;
            if (iperf_time_diff(&now, &last_receive_time, &diff_time) == 0) {
                t_usecs = iperf_time_in_usecs(&diff_time);

                /* We're in the state where we're still accepting connections */
                if (test->state == IPERF_START) {
                    if (test->settings->idle_timeout > 0 && t_usecs >= test->settings->idle_timeout * SEC_TO_US) {
                        test->server_forced_idle_restarts_count += 1;
                        if (test->debug)
                            printf("Server restart (#%d) in idle state as no connection request was received for %d sec\n",
                                test->server_forced_idle_restarts_count, test->settings->idle_timeout);
                        cleanup_server(test);
			if ( iperf_get_test_one_off(test) ) {
			  if (test->debug)
                            printf("No connection request was received for %d sec in one-off mode; exiting.\n",
				   test->settings->idle_timeout);
			  exit(0);
			}

                        return 2;
                    }
                }

                /*
                 * Running a test. If we're receiving, be sure we're making
                 * progress (sender hasn't died/crashed).
                 */
                else if (test->mode != SENDER && t_usecs > rcv_timeout_us) {
                    /* Idle timeout if no new blocks received */
                    if (test->blocks_received == last_receive_blocks) {
                        test->server_forced_no_msg_restarts_count += 1;
                        i_errno = IENOMSG;
                        if (iperf_get_verbose(test))
                            iperf_err(test, "Server restart (#%d) during active test due to idle timeout for receiving data",
                                      test->server_forced_no_msg_restarts_count);
                        cleanup_server(test);
                        return -1;
                    }
                }
            }
        }

        /* See if the test is making progress */
        if (test->blocks_received > last_receive_blocks) {
            last_receive_blocks = test->blocks_received;
            last_receive_time = now;
        }

	if (result > 0) {
            if (FD_ISSET(test->listener, &read_set)) {
                if (test->state != CREATE_STREAMS) {
                    if (iperf_accept(test) < 0) {
			cleanup_server(test);
                        return -1;
                    }
                    FD_CLR(test->listener, &read_set);

                    // Set streams number
                    if (test->mode == BIDIRECTIONAL) {
                        streams_to_send = test->num_streams;
                        streams_to_rec = test->num_streams;
                    } else if (test->mode == RECEIVER) {
                        streams_to_rec = test->num_streams;
                        streams_to_send = 0;
                    } else {
                        streams_to_send = test->num_streams;
                        streams_to_rec = 0;
                    }
                }
            }
            if (FD_ISSET(test->ctrl_sck, &read_set)) {
                if (iperf_handle_message_server(test) < 0) {
		    cleanup_server(test);
                    return -1;
		}
                FD_CLR(test->ctrl_sck, &read_set);
            }

            if (test->state == CREATE_STREAMS) {
                if (FD_ISSET(test->prot_listener, &read_set)) {

                    if ((s = test->protocol->accept(test)) < 0) {
			cleanup_server(test);
                        return -1;
		    }

		    /* apply other common socket options */
                    if (iperf_common_sockopts(test, s) < 0)
                    {
                        cleanup_server(test);
                        return -1;
                    }

                    if (!is_closed(s)) {

#if defined(HAVE_TCP_USER_TIMEOUT)
		    if (test->protocol->id == Ptcp) {
                        int opt;
                        if ((opt = test->settings->snd_timeout)) {
                            if (setsockopt(s, IPPROTO_TCP, TCP_USER_TIMEOUT, &opt, sizeof(opt)) < 0) {
                                saved_errno = errno;
                                close(s);
                                cleanup_server(test);
                                errno = saved_errno;
                                i_errno = IESETUSERTIMEOUT;
                                return -1;
                            }
                        }
                    }
#endif /* HAVE_TCP_USER_TIMEOUT */

#if defined(HAVE_TCP_CONGESTION)
		    if (test->protocol->id == Ptcp) {
			if (test->congestion) {
			    if (setsockopt(s, IPPROTO_TCP, TCP_CONGESTION, test->congestion, strlen(test->congestion)) < 0) {
				/*
				 * ENOENT means we tried to set the
				 * congestion algorithm but the algorithm
				 * specified doesn't exist.  This can happen
				 * if the client and server have different
				 * congestion algorithms available.  In this
				 * case, print a warning, but otherwise
				 * continue.
				 */
				if (errno == ENOENT) {
				    warning("TCP congestion control algorithm not supported");
				}
				else {
				    saved_errno = errno;
				    close(s);
				    cleanup_server(test);
				    errno = saved_errno;
				    i_errno = IESETCONGESTION;
				    return -1;
				}
			    }
			}
			{
			    socklen_t len = TCP_CA_NAME_MAX;
			    char ca[TCP_CA_NAME_MAX + 1];
                            int rc;
			    rc = getsockopt(s, IPPROTO_TCP, TCP_CONGESTION, ca, &len);
                            if (rc < 0 && test->congestion) {
				saved_errno = errno;
				close(s);
				cleanup_server(test);
				errno = saved_errno;
				i_errno = IESETCONGESTION;
				return -1;
			    }
                            /*
                             * If not the first connection, discard prior
                             * congestion algorithm name so we don't leak
                             * duplicated strings.  We probably don't need
                             * the old string anyway.
                             */
                            if (test->congestion_used != NULL) {
                                free(test->congestion_used);
                            }
                            // Set actual used congestion alg, or set to unknown if could not get it
                            if (rc < 0)
                                test->congestion_used = strdup("unknown");
                            else
                                test->congestion_used = strdup(ca);
			    if (test->debug) {
				printf("Congestion algorithm is %s\n", test->congestion_used);
			    }
			}
		    }
#endif /* HAVE_TCP_CONGESTION */

                        if (rec_streams_accepted != streams_to_rec) {
                            flag = 0;
                            ++rec_streams_accepted;
                        } else if (send_streams_accepted != streams_to_send) {
                            flag = 1;
                            ++send_streams_accepted;
                        }

                        if (flag != -1) {
                            sp = iperf_new_stream(test, s, flag);
                            if (!sp) {
                                cleanup_server(test);
                                return -1;
                            }

                            if (s > test->max_fd) test->max_fd = s;

                            if (test->on_new_stream)
                                test->on_new_stream(sp);

                            flag = -1;
                        }
                    }
                    FD_CLR(test->prot_listener, &read_set);
                }


                if (rec_streams_accepted == streams_to_rec && send_streams_accepted == streams_to_send) {
                    if (test->protocol->id != Ptcp) {
                        FD_CLR(test->prot_listener, &test->read_set);
                        close(test->prot_listener);
                        test->prot_listener = -1;
                    } else {
                        if (test->no_delay || test->settings->mss || test->settings->socket_bufsize) {
                            FD_CLR(test->listener, &test->read_set);
                            close(test->listener);
			    test->listener = -1;
                            if ((s = netannounce(test->settings->domain, Ptcp, test->bind_address, test->bind_dev, test->server_port)) < 0) {
				cleanup_server(test);
                                i_errno = IELISTEN;
                                return -1;
                            }
                            test->listener = s;
                            FD_SET(test->listener, &test->read_set);
			    if (test->listener > test->max_fd) test->max_fd = test->listener;
                        }
                    }
                    test->prot_listener = -1;

		    /* Ensure that total requested data rate is not above limit */
		    iperf_size_t total_requested_rate = test->num_streams * test->settings->rate * (test->mode == BIDIRECTIONAL? 2 : 1);
		    if (test->settings->bitrate_limit > 0 && total_requested_rate > test->settings->bitrate_limit) {
                        if (iperf_get_verbose(test))
                            iperf_err(test, "Client total requested throughput rate of %" PRIu64 " bps exceeded %" PRIu64 " bps limit",
                                      total_requested_rate, test->settings->bitrate_limit);
			cleanup_server(test);
			i_errno = IETOTALRATE;
			return -1;
		    }

		    // Begin calculating CPU utilization
		    cpu_util(NULL);

		    if (iperf_set_send_state(test, TEST_START) != 0) {
			cleanup_server(test);
                        return -1;
		    }
                    if (iperf_init_test(test) < 0) {
			cleanup_server(test);
                        return -1;
		    }
		    if (create_server_timers(test) < 0) {
			cleanup_server(test);
                        return -1;
		    }
		    if (create_server_omit_timer(test) < 0) {
			cleanup_server(test);
                        return -1;
		    }
		    if (test->mode != RECEIVER)
			if (iperf_create_send_timers(test) < 0) {
			    cleanup_server(test);
			    return -1;
			}
		    if (iperf_set_send_state(test, TEST_RUNNING) != 0) {
			cleanup_server(test);
                        return -1;
		    }

                    /* Create and spin up threads */
                    pthread_attr_t attr;
                    if (pthread_attr_init(&attr) != 0) {
                        i_errno = IEPTHREADATTRINIT;
                        cleanup_server(test);
                    };

                    SLIST_FOREACH(sp, &test->streams, streams) {
                        if (pthread_create(&(sp->thr), &attr, &iperf_server_worker_run, sp) != 0) {
                            i_errno = IEPTHREADCREATE;
                            cleanup_server(test);
                            return -1;
                        }
                        sp->thread_created = 1;
                        if (test->debug_level >= DEBUG_LEVEL_INFO) {
                            iperf_printf(test, "Thread FD %d created\n", sp->socket);
                        }
                    }
                    if (test->debug_level >= DEBUG_LEVEL_INFO) {
                        iperf_printf(test, "All threads created\n");
                    }
                    if (pthread_attr_destroy(&attr) != 0) {
                        i_errno = IEPTHREADATTRDESTROY;
                        cleanup_server(test);
                    };

                    /* Reset receive-progress baseline after workers are ready */
                    last_receive_blocks = test->blocks_received;
                    iperf_time_now(&last_receive_time);
                }
            }
        }

	if (result == 0 ||
	    (timeout != NULL && timeout->tv_sec == 0 && timeout->tv_usec == 0)) {
	    /* Run the timers. */
	    iperf_time_now(&now);
	    tmr_run(&now);
	}
    }


    if (test->json_output) {
	if (iperf_json_finish(test) < 0)
	    return -1;
    }

    iflush(test);
    cleanup_server(test);

    if (test->server_affinity != -1)
	if (iperf_clearaffinity(test) != 0)
	    return -1;

    return 0;
}
