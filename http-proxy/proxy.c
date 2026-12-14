#define _POSIX_C_SOURCE 200112L

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/time.h>
#include <unistd.h>
#include <pthread.h>
#include <semaphore.h>

#define DEFAULT_PORT "8080"
#define MAX_REQUEST 65536
#define IO_TIMEOUT_SECONDS 10
#define CONNECT_TIMEOUT_SECONDS 5
#define MAX_CLIENTS 64

static sem_t client_slots;

static void set_io_timeout(int fd)
{
    struct timeval timeout = { .tv_sec = IO_TIMEOUT_SECONDS, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

static void log_result(const char *target, int status, size_t bytes)
{
    time_t now = time(NULL);
    struct tm local_time;
    char timestamp[32];

    if (localtime_r(&now, &local_time) != NULL &&
        strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S%z",
                 &local_time) > 0) {
        printf("%s target=%s status=%d bytes=%zu\n",
               timestamp, target, status, bytes);
    } else {
        printf("timestamp=unknown target=%s status=%d bytes=%zu\n",
               target, status, bytes);
    }
    fflush(stdout);
}

static int send_all(int fd, const void *data, size_t length)
{
    const char *cursor = data;

    while (length > 0) {
        ssize_t sent = send(fd, cursor, length, 0);
        if (sent < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        cursor += sent;
        length -= (size_t)sent;
    }
    return 0;
}

static void send_error(int client_fd, int status, const char *reason)
{
    char response[256];
    int length = snprintf(response, sizeof(response),
                          "HTTP/1.1 %d %s\r\n"
                          "Content-Length: 0\r\n"
                          "Connection: close\r\n\r\n",
                          status, reason);
    if (length > 0 && (size_t)length < sizeof(response))
        (void)send_all(client_fd, response, (size_t)length);
}

static int connect_to_target(const char *host, const char *port)
{
    struct addrinfo hints;
    struct addrinfo *addresses = NULL;
    struct addrinfo *address;
    int fd = -1;
    int saw_timeout = 0;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(host, port, &hints, &addresses) != 0)
        return -1;

    for (address = addresses; address != NULL; address = address->ai_next) {
        struct pollfd poll_descriptor;
        int flags;
        int connect_error = 0;
        socklen_t error_length = sizeof(connect_error);

        fd = socket(address->ai_family, address->ai_socktype,
                    address->ai_protocol);
        if (fd < 0)
            continue;
        flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(fd);
            fd = -1;
            continue;
        }
        if (connect(fd, address->ai_addr, address->ai_addrlen) == 0) {
            (void)fcntl(fd, F_SETFL, flags);
            set_io_timeout(fd);
            break;
        }
        if (errno != EINPROGRESS) {
            close(fd);
            fd = -1;
            continue;
        }

        poll_descriptor.fd = fd;
        poll_descriptor.events = POLLOUT;
        poll_descriptor.revents = 0;
        int poll_result;
        do {
            poll_result = poll(&poll_descriptor, 1, CONNECT_TIMEOUT_SECONDS * 1000);
        } while (poll_result < 0 && errno == EINTR);
        if (poll_result == 0) {
            saw_timeout = 1;
            close(fd);
            fd = -1;
            continue;
        }
        if (poll_result < 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &connect_error,
                       &error_length) < 0 ||
            connect_error != 0) {
            close(fd);
            fd = -1;
            continue;
        }
        (void)fcntl(fd, F_SETFL, flags);
        set_io_timeout(fd);
        break;
    }

    freeaddrinfo(addresses);
    if (fd < 0 && saw_timeout)
        return -2;
    return fd;
}

static int parse_port(const char *text, char *port, size_t port_size)
{
    char *end = NULL;
    long value = strtol(text, &end, 10);

    if (text[0] == '\0' || end == text || *end != '\0' ||
        value < 1 || value > 65535)
        return -1;

    if (snprintf(port, port_size, "%ld", value) >= (int)port_size)
        return -1;
    return 0;
}

static int parse_http_target(char *target, char *host, size_t host_size,
                             char *port, size_t port_size, char *path,
                             size_t path_size)
{
    char *authority;
    char *authority_end;
    char *path_start;
    char *host_start;
    char *host_end;
    char *port_start = NULL;
    char port_text[16];
    size_t port_length;
    size_t host_length;

    if (strncasecmp(target, "http://", 7) != 0)
        return -1;

    authority = target + 7;
    authority_end = strpbrk(authority, "/?#");
    if (authority_end == NULL)
        authority_end = authority + strlen(authority);
    if (authority == authority_end || memchr(authority, '@',
                                               (size_t)(authority_end - authority)))
        return -1;

    host_start = authority;
    host_end = authority_end;

    if (*host_start == '[') {
        char *closing_bracket = memchr(host_start, ']', (size_t)(authority_end - host_start));
        if (closing_bracket == NULL)
            return -1;
        host_start++;
        host_end = closing_bracket;
        if (closing_bracket + 1 < authority_end) {
            if (closing_bracket[1] != ':')
                return -1;
            port_start = closing_bracket + 2;
        }
    } else {
        char *colon = memchr(host_start, ':', (size_t)(authority_end - host_start));
        if (colon != NULL) {
            if (memchr(colon + 1, ':', (size_t)(authority_end - colon - 1)) != NULL)
                return -1;
            host_end = colon;
            port_start = colon + 1;
        }
    }

    host_length = (size_t)(host_end - host_start);
    if (host_length == 0 || host_length >= host_size)
        return -1;
    memcpy(host, host_start, host_length);
    host[host_length] = '\0';

    if (port_start == NULL) {
        if (snprintf(port, port_size, "%s", "80") >= (int)port_size)
            return -1;
    } else {
        port_length = (size_t)(authority_end - port_start);
        if (port_length == 0 || port_length >= sizeof(port_text))
            return -1;
        memcpy(port_text, port_start, port_length);
        port_text[port_length] = '\0';
        if (parse_port(port_text, port, port_size) != 0)
            return -1;
    }

    path_start = authority_end;
    if (*path_start == '\0' || *path_start == '#') {
        if (snprintf(path, path_size, "%s", "/") >= (int)path_size)
            return -1;
    } else if (*path_start == '?') {
        if (snprintf(path, path_size, "/%s", path_start) >= (int)path_size)
            return -1;
    } else {
        char *fragment = strchr(path_start, '#');
        size_t length = fragment == NULL ? strlen(path_start)
                                         : (size_t)(fragment - path_start);
        if (length == 0 || length >= path_size)
            return -1;
        memcpy(path, path_start, length);
        path[length] = '\0';
    }

    return 0;
}

static int read_request_headers(int fd, char *buffer, size_t capacity,
                                size_t *request_length)
{
    size_t used = 0;

    while (used < capacity - 1) {
        ssize_t received = recv(fd, buffer + used, capacity - 1 - used, 0);
        if (received < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return -2;
            return -1;
        }
        if (received == 0)
            return -1;

        used += (size_t)received;
        buffer[used] = '\0';
        if (strstr(buffer, "\r\n\r\n") != NULL) {
            *request_length = used;
            return 0;
        }
    }
    return -1;
}

static int header_name_is(const char *line, size_t line_length,
                          const char *name)
{
    const char *colon = memchr(line, ':', line_length);
    size_t name_length = strlen(name);

    return colon != NULL && (size_t)(colon - line) == name_length &&
           strncasecmp(line, name, name_length) == 0;
}

static int connection_names_header(const char *headers_start,
                                   const char *headers_end,
                                   const char *name, size_t name_length)
{
    const char *line = headers_start;

    while (line < headers_end) {
        const char *line_end = strstr(line, "\r\n");
        const char *colon;
        if (line_end == NULL || line_end > headers_end)
            return 0;
        if (header_name_is(line, (size_t)(line_end - line), "Connection")) {
            colon = memchr(line, ':', (size_t)(line_end - line));
            const char *token = colon + 1;
            while (token < line_end) {
                const char *token_end;
                while (token < line_end &&
                       (*token == ' ' || *token == '\t' || *token == ','))
                    token++;
                token_end = token;
                while (token_end < line_end && *token_end != ',')
                    token_end++;
                while (token_end > token &&
                       (token_end[-1] == ' ' || token_end[-1] == '\t'))
                    token_end--;
                if ((size_t)(token_end - token) == name_length &&
                    strncasecmp(token, name, name_length) == 0)
                    return 1;
                token = token_end;
                while (token < line_end && *token != ',')
                    token++;
            }
        }
        line = line_end + 2;
    }
    return 0;
}

static int is_hop_by_hop_header(const char *line, size_t line_length,
                                const char *headers_start,
                                const char *headers_end)
{
    static const char *const hop_headers[] = {
        "Connection", "Proxy-Connection", "Keep-Alive", "TE", "Trailer",
        "Transfer-Encoding", "Upgrade"
    };
    const char *colon = memchr(line, ':', line_length);
    size_t name_length;
    size_t index;

    if (colon == NULL)
        return 0;
    name_length = (size_t)(colon - line);
    for (index = 0; index < sizeof(hop_headers) / sizeof(hop_headers[0]); index++) {
        if (strlen(hop_headers[index]) == name_length &&
            strncasecmp(line, hop_headers[index], name_length) == 0)
            return 1;
    }
    return connection_names_header(headers_start, headers_end, line,
                                   name_length);
}

static void handle_client(int client_fd)
{
    char request[MAX_REQUEST + 1];
    char host[256];
    char port[6];
    char path[MAX_REQUEST];
    char *line_end;
    char *header_end;
    char *first_space;
    char *second_space;
    char *headers_start;
    char *target;
    char *version;
    char *fragment;
    size_t request_length = 0;
    size_t headers_length;
    size_t outgoing_capacity;
    size_t outgoing_length;
    size_t outgoing_used;
    char *outgoing = NULL;
    int formatted_length;
    int target_fd = -1;
    int status = 400;
    int read_status;
    ssize_t received;
    char response[8192];
    size_t transferred = 0;
    char target_label[320] = "unknown";
    const char *error_reason = NULL;
    int host_header_present = 0;

    read_status = read_request_headers(client_fd, request, sizeof(request),
                                       &request_length);
    if (read_status != 0) {
        status = read_status == -2 ? 408 : 400;
        error_reason = read_status == -2 ? "Request Timeout" : "Bad Request";
        goto done;
    }
    (void)request_length;

    line_end = strstr(request, "\r\n");
    if (line_end == NULL) {
        error_reason = "Bad Request";
        goto done;
    }
    *line_end = '\0';

    first_space = strchr(request, ' ');
    if (first_space == NULL) {
        error_reason = "Bad Request";
        goto done;
    }
    *first_space = '\0';
    target = first_space + 1;
    second_space = strchr(target, ' ');
    if (second_space == NULL) {
        error_reason = "Bad Request";
        goto done;
    }
    *second_space = '\0';
    version = second_space + 1;
    if (strchr(version, ' ') != NULL ||
        (strcmp(version, "HTTP/1.0") != 0 && strcmp(version, "HTTP/1.1") != 0)) {
        error_reason = "Bad Request";
        goto done;
    }

    if (strcmp(request, "GET") != 0) {
        status = 501;
        error_reason = "Not Implemented";
        goto done;
    }

    fragment = strchr(target, '#');
    if (fragment != NULL)
        *fragment = '\0';
    if (parse_http_target(target, host, sizeof(host), port, sizeof(port),
                          path, sizeof(path)) != 0) {
        error_reason = "Bad Request";
        goto done;
    }
    (void)snprintf(target_label, sizeof(target_label), "%s:%s", host, port);
    status = 0;

    headers_start = line_end + 2;
    header_end = headers_start[0] == '\r' && headers_start[1] == '\n'
        ? headers_start : strstr(headers_start, "\r\n\r\n");
    if (header_end == NULL) {
        status = 400;
        error_reason = "Bad Request";
        goto done;
    }
    headers_length = (size_t)(header_end - headers_start);
    outgoing_capacity = strlen(path) + strlen(version) + headers_length + 128;
    outgoing = malloc(outgoing_capacity);
    if (outgoing == NULL) {
        status = 500;
        error_reason = "Internal Server Error";
        goto done;
    }

    formatted_length = snprintf(outgoing, outgoing_capacity,
                                "GET %s %s\r\n", path, version);
    if (formatted_length < 0 || (size_t)formatted_length >= outgoing_capacity) {
        status = 500;
        error_reason = "Internal Server Error";
        goto done;
    }
    outgoing_used = (size_t)formatted_length;

    for (char *header = headers_start; header < header_end;) {
        char *header_line_end = strstr(header, "\r\n");
        size_t header_line_length;
        const char *colon;

        if (header_line_end == NULL || header_line_end > header_end) {
            status = 400;
            error_reason = "Bad Request";
            goto done;
        }
        header_line_length = (size_t)(header_line_end - header);
        colon = memchr(header, ':', header_line_length);
        if (colon == NULL || colon == header) {
            status = 400;
            error_reason = "Bad Request";
            goto done;
        }
        if (header_name_is(header, header_line_length, "Host"))
            host_header_present = 1;
        if (!is_hop_by_hop_header(header, header_line_length, headers_start,
                                  header_end)) {
            if (outgoing_used + header_line_length + 2 >= outgoing_capacity) {
                status = 500;
                error_reason = "Internal Server Error";
                goto done;
            }
            memcpy(outgoing + outgoing_used, header, header_line_length);
            outgoing_used += header_line_length;
            memcpy(outgoing + outgoing_used, "\r\n", 2);
            outgoing_used += 2;
        }
        header = header_line_end + 2;
    }

    if (!host_header_present) {
        if (strchr(host, ':') != NULL) {
            formatted_length = strcmp(port, "80") == 0
                ? snprintf(outgoing + outgoing_used,
                           outgoing_capacity - outgoing_used,
                           "Host: [%s]\r\n", host)
                : snprintf(outgoing + outgoing_used,
                           outgoing_capacity - outgoing_used,
                           "Host: [%s]:%s\r\n", host, port);
        } else {
            formatted_length = strcmp(port, "80") == 0
                ? snprintf(outgoing + outgoing_used,
                           outgoing_capacity - outgoing_used,
                           "Host: %s\r\n", host)
                : snprintf(outgoing + outgoing_used,
                           outgoing_capacity - outgoing_used,
                           "Host: %s:%s\r\n", host, port);
        }
        if (formatted_length < 0 ||
            (size_t)formatted_length >= outgoing_capacity - outgoing_used) {
            status = 500;
            error_reason = "Internal Server Error";
            goto done;
        }
        outgoing_used += (size_t)formatted_length;
    }

    formatted_length = snprintf(outgoing + outgoing_used,
                                outgoing_capacity - outgoing_used,
                                "Connection: close\r\n\r\n");
    if (formatted_length < 0 ||
        (size_t)formatted_length >= outgoing_capacity - outgoing_used) {
        status = 500;
        error_reason = "Internal Server Error";
        goto done;
    }
    outgoing_length = outgoing_used + (size_t)formatted_length;

    target_fd = connect_to_target(host, port);
    if (target_fd < 0) {
        status = target_fd == -2 ? 504 : 502;
        error_reason = target_fd == -2 ? "Gateway Timeout" : "Bad Gateway";
        target_fd = -1;
        goto done;
    }
    if (send_all(target_fd, outgoing, outgoing_length) != 0) {
        status = 502;
        error_reason = "Bad Gateway";
        goto done;
    }
    free(outgoing);
    outgoing = NULL;

    while ((received = recv(target_fd, response, sizeof(response), 0)) > 0) {
        if (status == 0) {
            int upstream_status;
            if (sscanf(response, "HTTP/%*s %d", &upstream_status) == 1)
                status = upstream_status;
        }
        if (send_all(client_fd, response, (size_t)received) != 0)
            break;
        transferred += (size_t)received;
    }

    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        transferred == 0) {
        status = 504;
        send_error(client_fd, status, "Gateway Timeout");
    } else if (status == 0 && transferred == 0) {
        status = 502;
        send_error(client_fd, status, "Bad Gateway");
    }

done:
    if (error_reason != NULL)
        send_error(client_fd, status, error_reason);
    if (outgoing != NULL)
        free(outgoing);
    if (target_fd >= 0)
        close(target_fd);
    log_result(target_label, status, transferred);
}

static int create_listener(const char *bind_address, const char *port)
{
    struct addrinfo hints;
    struct addrinfo *addresses = NULL;
    struct addrinfo *address;
    int listener = -1;
    int reuse = 1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(bind_address, port, &hints, &addresses) != 0)
        return -1;

    for (address = addresses; address != NULL; address = address->ai_next) {
        listener = socket(address->ai_family, address->ai_socktype,
                          address->ai_protocol);
        if (listener < 0)
            continue;
        (void)setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        if (bind(listener, address->ai_addr, address->ai_addrlen) == 0 &&
            listen(listener, 16) == 0)
            break;
        close(listener);
        listener = -1;
    }

    freeaddrinfo(addresses);
    return listener;
}

static void *client_worker(void *argument)
{
    int client_fd = *(int *)argument;
    free(argument);
    set_io_timeout(client_fd);
    handle_client(client_fd);
    close(client_fd);
    (void)sem_post(&client_slots);
    return NULL;
}

int main(int argc, char **argv)
{
    const char *port = argc > 1 ? argv[1] : DEFAULT_PORT;
    const char *bind_address = argc > 2 ? argv[2] : "127.0.0.1";
    int listener;

    if (argc > 3) {
        fprintf(stderr, "Usage: %s [port] [bind-address]\n", argv[0]);
        return EXIT_FAILURE;
    }

    signal(SIGPIPE, SIG_IGN);
    listener = create_listener(bind_address, port);
    if (listener < 0) {
        fprintf(stderr, "Could not listen on port %s\n", port);
        return EXIT_FAILURE;
    }
    if (sem_init(&client_slots, 0, MAX_CLIENTS) != 0) {
        perror("sem_init");
        close(listener);
        return EXIT_FAILURE;
    }

    printf("HTTP proxy listening on %s:%s\n", bind_address, port);
    fflush(stdout);

    for (;;) {
        int client_fd = accept(listener, NULL, NULL);
        int *client_argument;
        pthread_t worker;
        if (client_fd < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            continue;
        }
        if (sem_trywait(&client_slots) != 0) {
            send_error(client_fd, 503, "Service Unavailable");
            log_result("unknown", 503, 0);
            close(client_fd);
            continue;
        }
        client_argument = malloc(sizeof(*client_argument));
        if (client_argument == NULL) {
            send_error(client_fd, 503, "Service Unavailable");
            log_result("unknown", 503, 0);
            close(client_fd);
            (void)sem_post(&client_slots);
            continue;
        }
        *client_argument = client_fd;
        if (pthread_create(&worker, NULL, client_worker, client_argument) != 0) {
            free(client_argument);
            send_error(client_fd, 503, "Service Unavailable");
            log_result("unknown", 503, 0);
            close(client_fd);
            (void)sem_post(&client_slots);
            continue;
        }
        (void)pthread_detach(worker);
    }
}
