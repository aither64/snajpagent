/* SPDX-License-Identifier: GPL-2.0-only */
#include "session_client.h"
#include "base.h"
#include "fs.h"
#include "term_host.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define HANDSHAKE_MS 15000u
#define STALL_MS 5000u

static void
packet_clear(struct snag_session_packet *packet)
{
    packet->used = packet->offset = 0u;
}

static int
nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    int descriptor = fcntl(fd, F_GETFD);
    if (flags < 0 || descriptor < 0 ||
        fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFD, descriptor | FD_CLOEXEC) < 0) return -1;
    return 0;
}

int
snag_session_client_init(struct snag_session_client *client, int terminal, int peer)
{
    memset(client, 0, sizeof(*client));
    client->terminal = client->peer = client->target = -1;
    if (snag_terminal_profile_capture(&client->profile) < 0) return -1;
    if (nonblocking(terminal) < 0 || (peer >= 0 && nonblocking(peer) < 0)) return -1;
    client->terminal = terminal;
    client->peer = peer;
    client->geometry[0] = 24u;
    client->geometry[2] = 80u;
    return 0;
}

void
snag_session_client_close(struct snag_session_client *client)
{
    if (client->terminal >= 0) (void)close(client->terminal);
    if (client->peer >= 0) (void)close(client->peer);
    if (client->target >= 0) (void)close(client->target);
    client->terminal = client->peer = client->target = -1;
}

int
snag_session_client_resize(struct snag_session_client *client, unsigned int rows, unsigned int cols)
{
    if (!rows || !cols || rows > 65535u || cols > 65535u) return snag_errno(EINVAL);
    client->geometry[0] = (unsigned char)rows;
    client->geometry[1] = (unsigned char)(rows >> 8u);
    client->geometry[2] = (unsigned char)cols;
    client->geometry[3] = (unsigned char)(cols >> 8u);
    client->resize_pending = true;
    return 0;
}

int
snag_session_client_attach(struct snag_session_client *client, int target)
{
    if (client->target >= 0 || target == client->peer) return snag_errno(EBUSY);
    if (target < 0 || nonblocking(target) < 0) return -1;
    if (snag_session_packet_set(&client->target_output, SNAG_SESSION_RESERVE, NULL, 0u) < 0)
        return -1;
    packet_clear(&client->target_input);
    client->target = target;
    client->target_verified = false;
    client->phase = SNAG_CLIENT_RESERVING;
    client->target_deadline = snag_session_clock_ms() + HANDSHAKE_MS;
    return 0;
}

int
snag_session_client_continue(struct snag_session_client *client)
{
    if (client->target >= 0 || client->input.used || client->output_pending ||
        client->ack_pending || client->incoming.used)
        return snag_errno(EBUSY);
    if (client->peer < 0) return snag_errno(ENOTCONN);
    client->voice_offered = client->voice_released = false;
    if (snag_session_commit_set(&client->target_output, client->geometry, &client->profile) < 0)
        return -1;
    client->target = client->peer;
    client->target_verified = true;
    client->peer = -1;
    packet_clear(&client->target_input);
    client->phase = SNAG_CLIENT_COMMITTING;
    client->target_deadline = snag_session_clock_ms() + HANDSHAKE_MS;
    return 0;
}

int
snag_session_client_error(struct snag_session_client *client, const char *text)
{
    if (client->peer < 0 || client->peer_draining) return snag_errno(ENOTCONN);
    if (client->input.used) return snag_errno(EAGAIN);
    size_t length = strlen(text);
    if (!length || length >= sizeof(client->event_data)) return snag_errno(EINVAL);
    if (client->target < 0) client->voice_offered = client->voice_released = false;
    return snag_session_packet_set(&client->input, SNAG_SESSION_ERROR, text, length);
}

static void
target_failed(struct snag_session_client *client, const char *text,
               enum snag_session_message *event)
{
    if (client->target >= 0) (void)close(client->target);
    client->target = -1;
    client->target_deadline = 0u;
    client->voice_offered = client->voice_released = false;
    packet_clear(&client->target_input);
    packet_clear(&client->target_output);
    client->event_length = strlen(text);
    if (client->event_length >= sizeof(client->event_data))
        client->event_length = sizeof(client->event_data) - 1u;
    memcpy(client->event_data, text, client->event_length);
    client->event_data[client->event_length] = 0;
    *event = SNAG_SESSION_ERROR;
}

static int
target_read(struct snag_session_client *client, enum snag_session_message *event)
{
    if (!client->target_verified) {
        int verified = snag_session_peer_verify(client->target);
        if (verified < 0) {
            target_failed(client, "destination peer authentication failed", event);
            return 0;
        }
        if (!verified) return 0;
        client->target_verified = true;
    }
    struct snag_session_packet *packet = &client->target_input;
    int rc = snag_session_packet_read(client->target, packet);
    if (rc < 0) {
        target_failed(client, client->replacement_requested ?
            "running owner does not support moving an occupied terminal; "
            "detach the old terminal first" :
            "destination connection ended before attachment", event);
        return 0;
    }
    if (!rc) return 0;
    enum snag_session_message type = snag_session_packet_type(packet);
    size_t length = snag_session_packet_length(packet);
    if (type == SNAG_SESSION_PROGRESS && !length &&
        client->phase == SNAG_CLIENT_COMMITTING && !client->target_output.used) {
        client->target_deadline = snag_session_clock_ms() + HANDSHAKE_MS;
        packet_clear(packet);
        return 0;
    }
    if (type == SNAG_SESSION_ERROR) {
        char message[sizeof(client->event_data)];
        if (length >= sizeof(message)) length = sizeof(message) - 1u;
        memcpy(message, packet->bytes + SNAG_SESSION_HEADER, length);
        message[length] = 0;
        target_failed(client, length ? message : "destination refused attachment", event);
        return 0;
    }
    if (type != SNAG_SESSION_READY || length || client->target_output.used ||
        client->phase == SNAG_CLIENT_READY) {
        target_failed(client, "invalid destination attachment acknowledgement", event);
        return 0;
    }
    if (client->phase == SNAG_CLIENT_RESERVING && client->voice_offered) {
        rc = snag_session_packet_set(&client->target_output, SNAG_SESSION_OFFER,
            client->voice_offer, sizeof(client->voice_offer));
        if (rc < 0) return -1;
        client->phase = SNAG_CLIENT_OFFERING;
    } else if (client->phase == SNAG_CLIENT_RESERVING || client->phase == SNAG_CLIENT_OFFERING) {
        rc = snag_session_commit_set(&client->target_output, client->geometry, &client->profile);
        if (rc < 0) return -1;
        client->phase = SNAG_CLIENT_COMMITTING;
    } else client->phase = SNAG_CLIENT_READY;
    client->target_deadline = snag_session_clock_ms() + HANDSHAKE_MS;
    packet_clear(packet);
    return 0;
}

static int
commit_target(struct snag_session_client *client, enum snag_session_message *event)
{
    if (client->target < 0 || client->phase != SNAG_CLIENT_READY ||
        client->output_pending || client->input.used || client->ack_pending ||
        client->incoming.used) return 0;
    if (client->peer >= 0) {
        /* A full close makes the relay discard unread frames on POLLHUP.
         * Write EOF lets it consume queued input/ACKs before normal closure. */
        if (!client->peer_draining) {
            if (client->voice_offered) {
                if (snag_session_packet_set(&client->input, SNAG_SESSION_RELEASE,
                        client->voice_offer, 16u) < 0) return -1;
            } else if (shutdown(client->peer, SHUT_WR) < 0) return -1;
            client->peer_draining = true;
        }
        return 0;
    }
    if (client->voice_offered && !client->voice_released) return snag_errno(EPROTO);
    client->peer = client->target;
    client->quitting = client->peer_ended = false;
    client->target = -1;
    client->target_deadline = 0u;
    packet_clear(&client->output);
    /* The destination cannot activate attachment-bound resources while the
     * frontend still belongs to the source. New input follows this frame. */
    const unsigned char *mode = client->voice_offered ?
        &client->voice_offer[SNAG_SESSION_VOICE_MODE] : NULL;
    if (snag_session_packet_set(&client->input, SNAG_SESSION_BOUND, mode, mode ? 1u : 0u) < 0)
        return -1;
    client->voice_offered = client->voice_released = false;
    *event = SNAG_SESSION_READY;
    return 1;
}

static int
terminal_write(struct snag_session_client *client)
{
    size_t length = snag_session_packet_length(&client->output);
    const unsigned char *p = client->output.bytes + SNAG_SESSION_HEADER;
    ssize_t n = write(client->terminal, p + client->terminal_offset,
                       length - client->terminal_offset);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    if (!n) return snag_errno(EIO);
    client->terminal_deadline = snag_session_clock_ms() + STALL_MS;
    if (memchr(p + client->terminal_offset, '\033', (size_t)n)) client->ansi_output = true;
    client->terminal_offset += (size_t)n;
    client->ack_pending = true;
    if (client->terminal_offset == length) {
        packet_clear(&client->output);
        client->output_pending = false;
        client->terminal_deadline = 0u;
    }
    return 0;
}

static int
peer_read(struct snag_session_client *client, enum snag_session_message *event)
{
    int rc = snag_session_packet_read(client->peer, &client->incoming);
    if (rc < 0) {
        client->peer_ended = errno == ECONNRESET;
        if (client->peer_draining && client->peer_ended && client->target >= 0) {
            if (client->voice_offered && !client->voice_released) return 1;
            (void)close(client->peer);
            client->peer = -1;
            client->peer_draining = false;
            packet_clear(&client->incoming);
            return 0;
        }
        return 1;
    }
    if (!rc) return 0;
    /* Cutover has frozen source display and controls. Consume its final bytes
     * without displaying unacknowledgeable output or retargeting old controls. */
    if (client->peer_draining) {
        if (snag_session_packet_type(&client->incoming) == SNAG_SESSION_RELEASED) {
            const unsigned char *receipt = client->incoming.bytes + SNAG_SESSION_HEADER;
            if (!client->voice_offered || client->voice_released ||
                snag_session_packet_length(&client->incoming) != 17u ||
                memcmp(receipt, client->voice_offer, 16u) ||
                receipt[16] > SNAG_SESSION_VOICE_MUTED) return snag_errno(EPROTO);
            client->voice_offer[SNAG_SESSION_VOICE_MODE] = receipt[16];
            client->voice_released = true;
        }
        packet_clear(&client->incoming);
        return 0;
    }
    enum snag_session_message type = snag_session_packet_type(&client->incoming);
    size_t length = snag_session_packet_length(&client->incoming);
    const unsigned char *bytes = client->incoming.bytes + SNAG_SESSION_HEADER;
    if (type == SNAG_SESSION_QUITTING && !length) {
        /* An accepted hard escape announces intent; only peer EOF completes it. */
        client->quitting = true;
        packet_clear(&client->incoming);
        return 0;
    }
    if (type == SNAG_SESSION_OUTPUT && length) {
        if (client->output_pending || client->ack_pending) return snag_errno(EPROTO);
        client->output = client->incoming;
        packet_clear(&client->incoming);
        client->output_pending = true;
        client->terminal_offset = 0u;
        client->terminal_deadline = snag_session_clock_ms() + STALL_MS;
        return 0;
    }
    bool valid = (type == SNAG_SESSION_DETACH && !length) ||
                 (type == SNAG_SESSION_SUSPEND && !length) ||
                 (type == SNAG_SESSION_EXIT && length == 1u) ||
                 (type == SNAG_SESSION_SWITCH && ((length >= 8u && length <= 32u) ||
                     length == SNAG_ID_HEX_LEN + SNAG_SESSION_VOICE_BYTES)) ||
                 (type == SNAG_SESSION_COMMAND && length == SNAG_SESSION_COMMAND_BYTES + 1u &&
                    bytes[SNAG_SESSION_COMMAND_BYTES] <= 1u) ||
                 (type == SNAG_SESSION_ERROR && length && length < sizeof(client->event_data));
    if (!valid) return snag_errno(EPROTO);
    /* Ordinary controls stay after their display bytes. Only hard-exit intent
     * is consumed ahead of the physical writer, and it still waits for EOF. */
    if (client->output_pending) return 0;
    if (type == SNAG_SESSION_SWITCH) {
        client->voice_offered = length > SNAG_ID_HEX_LEN;
        client->voice_released = false;
        if (client->voice_offered) {
            memcpy(client->voice_offer, bytes + SNAG_ID_HEX_LEN, sizeof(client->voice_offer));
            if (client->voice_offer[SNAG_SESSION_VOICE_MODE] > SNAG_SESSION_VOICE_MUTED)
                return snag_errno(EPROTO);
            length = SNAG_ID_HEX_LEN;
        }
        for (size_t i = 0u; i < length; ++i)
            if (!strchr("0123456789abcdef", bytes[i]) || !bytes[i]) return snag_errno(EPROTO);
    }
    memcpy(client->event_data, bytes, length);
    client->event_data[length] = 0;
    client->event_length = length;
    packet_clear(&client->incoming);
    *event = type;
    return 0;
}

static int
wait_deadline(int timeout, uint64_t now, uint64_t deadline)
{
    if (!deadline) return timeout;
    int remaining = deadline <= now ? 0 : (int)(deadline - now);
    return timeout < 0 || remaining < timeout ? remaining : timeout;
}

int
snag_session_client_step(struct snag_session_client *client, int timeout_ms,
                          enum snag_session_message *event)
{
    *event = 0;
    client->event_length = 0u;
    if (timeout_ms < -1 || client->terminal < 0) return snag_errno(EINVAL);
    uint64_t now = snag_session_clock_ms();
    if (client->terminal_deadline && now >= client->terminal_deadline) return snag_errno(ETIMEDOUT);
    if (client->peer >= 0 && client->ack_pending && !client->input.used) {
        unsigned char offset[2] = {(unsigned char)client->terminal_offset,
                                  (unsigned char)(client->terminal_offset >> 8u)};
        if (snag_session_packet_set(&client->input, SNAG_SESSION_OUTPUT_ACK,
                                     offset, sizeof(offset)) < 0) return -1;
        client->ack_pending = false;
    }
    if (client->target_deadline && now >= client->target_deadline) {
        target_failed(client, client->peer_draining ?
            "source connection did not finish draining after destination acceptance" :
            client->peer >= 0 ?
            "destination attachment timed out; original session retained" :
            "destination attachment timed out", event);
        return 0;
    }
    int committed = commit_target(client, event);
    if (committed) return committed < 0 ? -1 : 0;
    if (client->resize_pending && client->peer >= 0 && client->target < 0 &&
        !client->peer_draining && !client->input.used) {
        if (snag_session_packet_set(&client->input, SNAG_SESSION_RESIZE,
                                    client->geometry, sizeof(client->geometry)) < 0) return -1;
        client->resize_pending = false;
    }
    timeout_ms = wait_deadline(timeout_ms, now, client->target_deadline);
    timeout_ms = wait_deadline(timeout_ms, now, client->terminal_deadline);
    bool incoming_ready = client->incoming.used >= SNAG_SESSION_HEADER &&
        client->incoming.used == SNAG_SESSION_HEADER +
                                 snag_session_packet_length(&client->incoming);
    if (incoming_ready && !client->output_pending) timeout_ms = 0;
    /* Keep source input usable until acceptance, then drain only its queued frame. */
    bool source_input = client->peer >= 0 && !client->peer_draining && !client->input_blocked &&
        (client->target < 0 || client->phase != SNAG_CLIENT_READY);
    struct pollfd fds[] = {
        {client->terminal, (source_input && !client->input.used ?
            POLLIN : 0) | (client->output_pending ? POLLOUT : 0), 0},
        {client->peer, (!incoming_ready ? POLLIN : 0) |
            (client->input.used ? POLLOUT : 0), 0},
        {client->target, (client->phase != SNAG_CLIENT_READY ? POLLIN : 0) |
            (client->target_output.used ? POLLOUT : 0), 0}
    };
    int rc = poll(fds, sizeof(fds) / sizeof(fds[0]), timeout_ms);
    if (rc < 0) return errno == EINTR ? 0 : -1;
    if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) return 1;
    if (fds[1].revents & POLLHUP && client->output_pending) {
        /* A dead owner cannot wait for a stalled physical writer. Drain its
         * remaining control frames; no old display bytes are replayed later. */
        client->output_pending = false;
        client->ack_pending = false;
        client->terminal_deadline = 0u;
        packet_clear(&client->output);
    }
    /* PTY poll readiness can lag a drained master on macOS. Try the
     * nonblocking writer after every bounded wait; EAGAIN retains its deadline. */
    if (client->output_pending && terminal_write(client) < 0) return -1;
    /* The poll's readable input precedes any destination ACK in this batch. */
    if (fds[0].revents & POLLIN && !client->input.used) {
        unsigned char bytes[SNAG_SESSION_FRAME_MAX];
        ssize_t n = read(client->terminal, bytes, sizeof(bytes));
        if (n < 0) {
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
        }
        if (!n) return 1;
        if (snag_session_packet_set(&client->input, SNAG_SESSION_INPUT, bytes, (size_t)n) < 0) {
            return -1;
        }
    }
    if (client->target >= 0) {
        if (client->target_output.used && fds[2].revents & POLLOUT) {
            rc = snag_session_packet_write(client->target, &client->target_output);
            if (rc < 0) {
                target_failed(client, "cannot send destination attachment handshake", event);
                return 0;
            }
            if (rc == 1) packet_clear(&client->target_output);
        }
        if (fds[2].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            if (client->phase == SNAG_CLIENT_READY) {
                target_failed(client, client->peer_draining ?
                    "destination disconnected after acceptance; source connection is closing" :
                    "destination disconnected before transfer", event);
            } else if (target_read(client, event) < 0) return -1;
            if (*event) return 0;
        }
    }
    if (client->peer >= 0 && client->input.used && fds[1].revents & POLLOUT &&
        !(fds[1].revents & POLLHUP)) {
        rc = snag_session_packet_write(client->peer, &client->input);
        if (rc < 0) return 1;
        if (rc == 1) packet_clear(&client->input);
    }
    committed = commit_target(client, event);
    if (committed) return committed < 0 ? -1 : 0;
    if (client->peer >= 0 && (incoming_ready ||
        fds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
        rc = peer_read(client, event);
        if (rc || *event) return rc;
    }
    return 0;
}
static volatile sig_atomic_t terminal_signal, terminal_resize;

static void
terminal_control(int number)
{
    if (number == SIGWINCH) terminal_resize = 1;
    else terminal_signal = number;
}

static int
terminal_geometry(struct snag_session_client *client)
{
    struct winsize size;
    if (ioctl(client->terminal, TIOCGWINSZ, &size) < 0) return -1;
    return snag_session_client_resize(client, size.ws_row ? size.ws_row : 24u,
                                      size.ws_col ? size.ws_col : 80u);
}

static int
confirm_terminal_move(int fd, const volatile sig_atomic_t *cancelled)
{
    static const char prompt[] =
        "\r\nSession is attached elsewhere. Move it to this terminal? [y/N] ";
    if (snag_write_full(fd, prompt, sizeof(prompt) - 1u) < 0) return -1;
    char answer = 0;
    bool invalid = false;
    while (!terminal_signal && !(cancelled && *cancelled)) {
        struct pollfd input = {fd, POLLIN, 0};
        int rc = poll(&input, 1u, 50);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) return -1;
        if (input.revents & (POLLHUP | POLLERR | POLLNVAL)) return 1;
        if (!(input.revents & POLLIN)) continue;
        unsigned char byte;
        ssize_t n = read(fd, &byte, 1u);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) return n < 0 ? -1 : 1;
        if (byte == '\r' || byte == '\n') {
            if (snag_write_full(fd, "\r\n", 2u) < 0) return -1;
            return !invalid && (answer == 'y' || answer == 'Y') ? 0 : 1;
        }
        if (byte == 3u || byte == 4u || byte == 27u) return 1;
        if (byte == 127u || byte == 8u) {
            answer = 0;
            invalid = false;
            if (snag_write_full(fd, "\b \b", 3u) < 0) return -1;
        } else {
            if (answer) invalid = true;
            else answer = (char)byte;
            if (byte >= 32u && byte < 127u && snag_write_full(fd, &byte, 1u) < 0) return -1;
        }
    }
    return 1;
}

static int
terminal_client(int peer, bool attached, uint64_t child, snag_session_connect_fn connect,
    void *opaque, struct snag_session_typeahead *typeahead, bool inherited,
    char *error, size_t error_size)
{
    struct snag_session_client client = {.terminal = -1, .peer = -1, .target = -1};
    struct snag_shutdown shutdown;
    struct snag_term_host host;
    struct termios original, raw;
    bool signals = false, controls = false, raw_active = false;
    char notice[256] = {0};
    char destination[SNAG_ID_HEX_LEN + 1u] = "";
    struct snag_buf *prefix = typeahead ? &typeahead->bytes : NULL;
    const volatile sig_atomic_t *cancelled = typeahead ? typeahead->cancelled : NULL;
    int terminal = -1, result = -1, notice_peer = -1;
    size_t queued = 0u;
    bool command = typeahead && typeahead->command[0];
    bool command_sent = false;
    bool move_attempted = false;
    uint64_t command_deadline = 0u;
    terminal_signal = terminal_resize = 0;
    if (typeahead) typeahead->signal = 0;
    if (error_size) error[0] = '\0';
    if (cancelled && *cancelled) {
        result = 128 + *cancelled;
        goto out;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        errno = ENOTTY;
        goto out;
    }
    terminal = snag_term_reopen(STDIN_FILENO, O_RDWR);
    if (terminal < 0 || tcgetattr(terminal, &original) < 0) goto out;
    if (snag_session_client_init(&client, terminal, attached ? peer : -1) < 0) goto out;
    terminal = -1;
    client.input_blocked = command;
    if (attached) peer = -1;
    if (!snag_terminal_profile_ansi(&client.profile)) {
        errno = ENOTSUP;
        (void)snag_errorf(error, error_size, "native attachment requires an ANSI-capable TERM");
        goto out;
    }
    if (terminal_geometry(&client) < 0) goto out;
    if (!attached) {
        if (snag_session_client_attach(&client, peer) < 0) goto out;
        peer = -1;
    }
    if (snag_shutdown_install(&shutdown, terminal_control, true) < 0) goto out;
    signals = true;
    memset(&host, 0, sizeof(host));
    if (snag_term_controls_install(&host, terminal_control, terminal_control) < 0) goto out;
    controls = true;
    raw = original;
    raw.c_iflag &= (tcflag_t)~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= (tcflag_t)~OPOST;
    raw.c_lflag &= (tcflag_t)~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag &= (tcflag_t)~(CSIZE | PARENB);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(client.terminal, TCSANOW, &raw) < 0) goto out;
    raw_active = true;
    while (!terminal_signal && !(cancelled && *cancelled)) {
        /* A diagnostic belongs to its source, never to a later session. */
        if (notice[0] && notice_peer != client.peer) notice[0] = '\0';
        if (terminal_resize) {
            terminal_resize = 0;
            if (terminal_geometry(&client) < 0) goto out;
        }
        if (notice[0] && client.target < 0) {
            if (client.peer < 0) {
                (void)snag_errorf(error, error_size, "%s", notice);
                goto out;
            }
            if (snag_session_client_error(&client, notice) == 0) notice[0] = '\0';
            else if (errno != EAGAIN) goto out;
        }
        if (command && !command_sent && client.peer >= 0 && client.target < 0 &&
            !client.input.used && !client.ack_pending && !client.resize_pending) {
            if (snag_session_packet_set(&client.input, SNAG_SESSION_COMMAND,
                typeahead->command, SNAG_SESSION_COMMAND_BYTES) < 0) goto out;
            command_sent = true;
            command_deadline = snag_session_clock_ms() + HANDSHAKE_MS;
        }
        if (command_deadline && snag_session_clock_ms() >= command_deadline) {
            (void)snag_fail(error, error_size, ETIMEDOUT,
                "terminal command acknowledgement timed out; inspect its receipt");
            goto out;
        }
        if (!client.input_blocked && prefix && prefix->len && !queued && client.peer >= 0 &&
            client.target < 0 && !client.input.used &&
            !client.ack_pending && !client.resize_pending) {
            queued = prefix->len < SNAG_SESSION_FRAME_MAX ?
                prefix->len : SNAG_SESSION_FRAME_MAX;
            if (snag_session_packet_set(&client.input, SNAG_SESSION_INPUT,
                prefix->data, queued) < 0) goto out;
        }
        enum snag_session_message event;
        int rc = snag_session_client_step(&client, 50, &event);
        if (queued && !client.input.used) {
            memmove(prefix->data, prefix->data + queued, prefix->len - queued);
            prefix->len -= queued;
            queued = 0u;
        }
        if (rc) {
            if (rc > 0 && client.quitting && client.peer_ended) result = 0;
            else if (rc > 0)
                (void)snag_errorf(error, error_size, "session terminal connection ended");
            goto out;
        }
        if (event == SNAG_SESSION_EXIT || event == SNAG_SESSION_DETACH) {
            result = event == SNAG_SESSION_EXIT ? client.event_data[0] : 0;
            goto out;
        }
        if (inherited && event == SNAG_SESSION_ERROR) {
            (void)snag_errorf(error, error_size, "%s", client.event_data);
            goto out;
        }
        if (inherited && (event == SNAG_SESSION_SWITCH || event == SNAG_SESSION_SUSPEND)) {
            (void)snag_errorf(error, error_size, "inherited terminal attachment has ended");
            goto out;
        }
        if (event == SNAG_SESSION_COMMAND) {
            if (!command || !command_sent ||
                memcmp(client.event_data, typeahead->command, SNAG_SESSION_COMMAND_BYTES)) {
                errno = EPROTO;
                goto out;
            }
            command_deadline = 0u;
            if (!client.event_data[SNAG_SESSION_COMMAND_BYTES]) {
                (void)snag_fail(error, error_size, EAGAIN,
                    "terminal command was not admitted; inspect its receipt");
                goto out;
            }
            client.input_blocked = false;
        } else if (event == SNAG_SESSION_ERROR) {
            if (!move_attempted && typeahead && typeahead->resume && client.peer < 0 &&
                !strcmp((const char *)client.event_data, SNAG_SESSION_BUSY)) {
                move_attempted = true;
                int confirmed = confirm_terminal_move(client.terminal, cancelled);
                if (confirmed < 0) goto out;
                if (confirmed) {
                    result = terminal_signal ? 128 + terminal_signal :
                        cancelled && *cancelled ? 128 + *cancelled : 0;
                    goto out;
                }
                int target = connect ? connect(opaque, typeahead->session, NULL,
                    error, error_size) : snag_errno(ENOTSUP);
                if (target < 0) goto out;
                if (snag_session_client_attach(&client, target) < 0) {
                    (void)close(target);
                    goto out;
                }
                const unsigned char replace = SNAG_SESSION_REPLACE;
                client.replacement_requested = true;
                if (snag_session_packet_set(&client.target_output, SNAG_SESSION_RESERVE,
                        &replace, 1u) < 0) goto out;
                continue;
            }
            destination[0] = 0;
            notice_peer = client.peer;
            (void)snprintf(notice, sizeof(notice), "%s", client.event_data);
        } else if (event == SNAG_SESSION_READY && destination[0]) {
            if (typeahead) memcpy(typeahead->session, destination, sizeof(destination));
            destination[0] = 0;
        } else if (event == SNAG_SESSION_SWITCH) {
            notice_peer = client.peer;
            notice[0] = '\0';
            destination[0] = 0;
            int target = connect ? connect(opaque, (const char *)client.event_data,
                destination, notice, sizeof(notice)) : snag_errno(ENOTSUP);
            if (target >= 0) {
                if (snag_session_client_attach(&client, target) < 0) {
                    int saved = errno;
                    (void)close(target);
                    (void)snprintf(notice, sizeof(notice), "cannot switch session: %s",
                        strerror(saved));
                    destination[0] = 0;
                }
            } else if (!notice[0]) {
                (void)snprintf(notice, sizeof(notice), "cannot connect session: %s",
                    strerror(errno));
            }
        } else if (event == SNAG_SESSION_SUSPEND) {
            if (client.target >= 0) {
                enum snag_session_message ignored;
                target_failed(&client, "session switch interrupted by suspension", &ignored);
                notice_peer = client.peer;
                (void)snprintf(notice, sizeof(notice), "%s", client.event_data);
            }
            while (client.input.used || client.ack_pending) {
                if (snag_session_client_step(&client, 50, &event) != 0) goto out;
                if (event == SNAG_SESSION_EXIT || event == SNAG_SESSION_DETACH) {
                    result = event == SNAG_SESSION_EXIT ? client.event_data[0] : 0;
                    goto out;
                }
            }
            if (typeahead && typeahead->suspend_terminal) {
                if (snag_term_input_restore(typeahead->suspend_terminal, false) < 0) goto out;
            } else if (tcsetattr(client.terminal, TCSANOW, &original) < 0) goto out;
            raw_active = false;
            if (snag_term_suspend() < 0) goto out;
            pid_t foreground;
            while (!terminal_signal && (foreground = tcgetpgrp(client.terminal)) > 0 &&
                   foreground != getpgrp())
                if (raise(SIGTTIN) < 0) goto out;
            if (terminal_signal) {
                result = 128 + terminal_signal;
                goto out;
            }
            if (tcsetattr(client.terminal, TCSANOW, &raw) < 0) goto out;
            raw_active = true;
            if (terminal_geometry(&client) < 0 || snag_session_client_continue(&client) < 0)
                goto out;
        }
    }
    result = 128 + (terminal_signal ? terminal_signal : cancelled ? *cancelled : 0);
out: {
        int saved = errno;
        if (typeahead) typeahead->signal = terminal_signal ? terminal_signal :
            cancelled ? *cancelled : 0;
        if (raw_active) {
            static const char reset[] = "\033[?2004l\033[0m\r\n";
            /* Plain/narrow owners may never have enabled ANSI terminal state. */
            if (client.ansi_output) {
                ssize_t ignored = write(client.terminal, reset, sizeof(reset) - 1u);
                (void)ignored;
            }
            if (tcsetattr(client.terminal, TCSANOW, &original) < 0 && result >= 0) {
                result = -1;
                saved = errno;
            }
        }
        if (controls) snag_term_controls_restore(&host);
        if (signals) snag_shutdown_finish(&shutdown);
        snag_session_client_close(&client);
        if (terminal >= 0) (void)close(terminal);
        if (peer >= 0) (void)close(peer);
        if (child) (void)waitpid((pid_t)child, NULL, WNOHANG);
        if (result < 0 && error_size && !error[0])
            (void)snag_errorf(error, error_size, "native terminal client: %s", strerror(saved));
        errno = saved;
        return result;
    }
}

int
snag_session_client_terminal(int peer, bool attached, uint64_t child,
    snag_session_connect_fn connect, void *opaque, struct snag_session_typeahead *typeahead,
    char *error, size_t error_size)
{
    return terminal_client(peer, attached, child, connect, opaque, typeahead, false,
        error, error_size);
}

#ifdef __linux__
static bool
connected_unix_stream(int fd)
{
    struct sockaddr_storage address;
    socklen_t address_size = sizeof(address);
    int type;
    socklen_t type_size = sizeof(type);
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_size) == 0 &&
        type_size == sizeof(type) && type == SOCK_STREAM &&
        getpeername(fd, (struct sockaddr *)&address, &address_size) == 0 &&
        address_size >= sizeof(address.ss_family) && address.ss_family == AF_UNIX;
}

int
snag_session_client_inherited_main(int argc)
{
    const int peer = 3;
    const char *failure;
    if (argc != 2) {
        (void)close(peer);
        (void)fprintf(stderr, "snajpagent: --internal-session-attach-fd accepts no arguments\n");
        return 2;
    }
    if (!connected_unix_stream(peer)) {
        failure = "fd 3 must be a connected Unix stream";
    } else if (!snag_session_host_supported()) {
        failure = "native attachment is unavailable on this host";
    } else if (!snag_text_locale_init()) {
        failure = "a UTF-8 locale is required";
    } else if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || !isatty(STDERR_FILENO)) {
        failure = "attachment requires terminal stdin, stdout and stderr";
    } else {
        /* Use the same stream for reserve, commit, display and keyboard input. */
        char error[256] = "";
        int rc = terminal_client(peer, false, 0u, NULL, NULL, NULL, true, error, sizeof(error));
        if (rc >= 0) return rc;
        (void)fprintf(stderr, "snajpagent: %s\n", error);
        return 3;
    }
    (void)close(peer);
    (void)fprintf(stderr, "snajpagent: %s\n", failure);
    return 3;
}
#endif
#else
int
snag_session_client_terminal(int peer, bool attached, uint64_t child,
                             snag_session_connect_fn connect, void *opaque,
    struct snag_session_typeahead *typeahead, char *error, size_t error_size)
{
    (void)peer;
    (void)attached;
    (void)child;
    (void)connect;
    (void)opaque;
    (void)typeahead;
    return snag_fail(error, error_size, ENOTSUP,
        "native terminal clients are unavailable on this host");
}

int
snag_session_client_init(struct snag_session_client *client, int terminal, int peer)
{
    (void)terminal;
    (void)peer;
    memset(client, 0, sizeof(*client));
    client->terminal = client->peer = client->target = -1;
    return snag_errno(ENOTSUP);
}

void
snag_session_client_close(struct snag_session_client *client)
{
    (void)client;
}

int
snag_session_client_resize(struct snag_session_client *client, unsigned int rows, unsigned int cols)
{
    (void)client;
    (void)rows;
    (void)cols;
    return snag_errno(ENOTSUP);
}

int
snag_session_client_attach(struct snag_session_client *client, int target)
{
    (void)client;
    (void)target;
    return snag_errno(ENOTSUP);
}

int
snag_session_client_continue(struct snag_session_client *client)
{
    (void)client;
    return snag_errno(ENOTSUP);
}

int
snag_session_client_error(struct snag_session_client *client, const char *text)
{
    (void)client;
    (void)text;
    return snag_errno(ENOTSUP);
}

int
snag_session_client_step(struct snag_session_client *client, int timeout_ms,
                          enum snag_session_message *event)
{
    (void)client;
    (void)timeout_ms;
    *event = 0;
    return snag_errno(ENOTSUP);
}
#endif /* !_WIN32 */
