#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <errno.h>
#include <ev.h>
#include "connection.h"
#include "connection_p.h"
#include "dfa.h"
#include "globals.h"
#include "log.h"
#include "utils.h"

static void kill_connection(struct connection_t* conn, struct ev_loop* loop)
{
    ev_io_stop(loop, &conn->io);
    ev_timer_stop(loop, &conn->tmr);
    ev_timer_stop(loop, &conn->delay);

    // Deliberately ignore failures
    shutdown(conn->io.fd, SHUT_RDWR);
    close(conn->io.fd);

    free(conn->buffer);
    free(conn->auth_failed);

    my_log(LOG_DAEMON | LOG_WARNING, "Closing connection for %s:%u", conn->ip, (unsigned int)conn->port);
    free(conn);
}

static void connection_timeout(struct ev_loop* loop, ev_timer* w, int revents)
{
    struct connection_t* conn = (struct connection_t*)w->data;
    my_log(LOG_AUTH | LOG_WARNING, "Connection timed out for %s:%u", conn->ip, (unsigned int)conn->port);
    kill_connection(conn, loop);
}

static void connection_callback(struct ev_loop* loop, ev_io* w, int revents)
{
    struct connection_t* conn = (struct connection_t*)w->data;
    int ok = 0;

    ev_io_stop(loop, w);
    ev_timer_again(loop, &conn->tmr);
    switch (conn->state) {
        case NEW_CONN:
            ok = handle_new_connection(conn, revents);
            break;

        case WRITING_GREETING:
            ok = handle_write(conn, revents, READING_AUTH);
            break;

        case READING_AUTH:
            ok = handle_auth(conn, revents);
            break;

        case WRITING_ASR:
            ok = handle_write(conn, revents, READING_ASR);
            break;

        case READING_ASR:
            ok = handle_auth_asr(conn, revents);
            break;

        case SLEEPING:
            ok = 1;
            ev_timer_stop(loop, &conn->tmr);
            break;

        case WRITING_OOO:
        case WRITING_AF:
            ok = handle_write(conn, revents, DONE);
            break;

        case DONE:
            /* Should not happen */
            break;
    }

    if (!ok || (revents & EV_ERROR) || conn->state == DONE) {
        kill_connection(conn, loop);
    }
    else {
        ev_io_set(w, w->fd, ok);
        ev_io_start(loop, w);
    }
}

void new_connection(struct ev_loop* loop, struct ev_io* w, int revents)
{
    struct sockaddr_storage sa;
    socklen_t len = sizeof(sa);
    if (revents & EV_READ) {
        int sock;
        do {
#ifdef _GNU_SOURCE
            sock = accept4(w->fd, (struct sockaddr*)&sa, &len, SOCK_NONBLOCK);
#else
            sock = accept(w->fd, (struct sockaddr*)&sa, &len);
#endif
        } while (-1 == sock && EINTR == errno);

        if (sock != -1) {
            struct connection_t* conn;

#ifndef _GNU_SOURCE
            if (-1 == make_nonblocking(sock)) {
                my_log(LOG_DAEMON | LOG_WARNING, "new_connection(): failed to make the accept()'ed socket non-blocking: %s", strerror(errno));
                close(sock);
                return;
            }
#endif

            conn = (struct connection_t*)calloc(1, sizeof(struct connection_t));
            if (conn == NULL) {
                my_log(LOG_DAEMON | LOG_WARNING, "new_connection(): failed to allocate memory for new connection: %s", strerror(errno));
                close(sock);
                return;
            }

            conn->loop  = loop;
            conn->state = NEW_CONN;
            ev_io_init(&conn->io, connection_callback, sock, EV_READ | EV_WRITE);
            ev_timer_init(&conn->tmr, connection_timeout, 0, 10);
            ev_timer_init(&conn->delay, do_auth_failed, globals.delay ? globals.delay : 0.01, 0);
            conn->io.data    = conn;
            conn->tmr.data   = conn;
            conn->delay.data = conn;

            get_ip_port(&sa, conn->ip, &conn->port);
            if (0 != getnameinfo((const struct sockaddr*)&sa, len, conn->host, sizeof(conn->host), NULL, 0, 0)) {
                memcpy(conn->host, conn->ip, strlen(conn->ip) + 1);
            }

            len = sizeof(sa);
            if (-1 != getsockname(sock, (struct sockaddr*)&sa, &len)) {
                get_ip_port(&sa, conn->my_ip, &conn->my_port);
            }
            else {
                my_log(LOG_DAEMON | LOG_WARNING, "WARNING: getsockname() failed: %s", strerror(errno));
                // `atoi()` is safe here because `globals.bind_port` has been validated already
                conn->my_port = (uint16_t)atoi(globals.bind_port);
                // `getsockname()` should not fail, but just in case, fall back to `0.0.0.0`
                memcpy(conn->my_ip, "0.0.0.0", sizeof("0.0.0.0"));
            }

            my_log(
                LOG_DAEMON | LOG_INFO,
                "New connection from %s:%u [%s] to %s:%u",
                conn->ip, (unsigned int)conn->port, conn->host,
                conn->my_ip, (unsigned int)conn->my_port
            );

            ev_io_start(loop, &conn->io);
        }
        else {
            my_log(LOG_DAEMON | LOG_WARNING, "accept() failed: %s", strerror(errno));
        }
    }
}
