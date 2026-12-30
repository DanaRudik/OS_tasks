#include "http.h"
#include "network.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define RESPONSE_BUFFER_SIZE 32768

#define OUTGOING_REQUEST_SIZE 16384
#define HTTP_BAD_GATEWAY 502
#define HTTP_BAD_GATEWAY_REASON "Bad Gateway"

#define RESPONSE_TIMEOUT (-2)
#define RESPONSE_HEADERS_INCOMPLETE (-2)

// Хранит информацию о заголовках и длине тела HTTP-ответа.
struct response_info {
    size_t buffer_length;
    size_t header_length;
    size_t content_length;
    int has_content_length;
};

void send_http_error(
    int client_fd,
    int status,
    const char *reason
)
{
    char body[256];

    int body_length = snprintf(
        body, sizeof(body), "%d %s\n", status, reason
    );

    if (body_length < 0 || (size_t)body_length >= sizeof(body)) {
        return;
    }

    char response[1024];

    int response_length = snprintf(
        response, sizeof(response),
        "HTTP/1.0 %d %s\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        status, reason, body_length, body
    );

    if (response_length < 0
        || (size_t)response_length >= sizeof(response)) {
        return;
    }

    send_all(client_fd, response, (size_t)response_length);
}

// Формирует и отправляет GET-запрос удалённому серверу.
static int send_get_request(
    int remote_fd,
    const struct destination *destination
)
{
    char *request = malloc(OUTGOING_REQUEST_SIZE);

    if (request == NULL) {
        perror("malloc");
        return -1;
    }

    int request_length = snprintf(
        request, OUTGOING_REQUEST_SIZE,
        "GET %s HTTP/1.0\r\n"
        "Host: %s:%s\r\n"
        "Connection: close\r\n"
        "\r\n",
        destination->path,
        destination->host,
        destination->port
    );

    if (request_length < 0
        || (size_t)request_length >= OUTGOING_REQUEST_SIZE) {
        fprintf(stderr, "Outgoing request is too large\n");
        free(request);
        return -1;
    }

    int result = send_all(
        remote_fd, request, (size_t)request_length
    );

    free(request);

    return result;
}

// Получает данные от сервера и обрабатывает ошибки recv().
static ssize_t receive_data(
    int remote_fd,
    char *buffer,
    size_t available
)
{
    ssize_t received;

    do {
        received = recv(remote_fd, buffer, available, 0);
    } while (received == -1 && errno == EINTR);

    if (received == -1) {
        int saved_errno = errno;

        if (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK) {
            fprintf(stderr, "Destination read timeout\n");
        } else {
            perror("recv from server");
        }

        errno = saved_errno;
    }

    return received;
}

// Получает и разбирает заголовки HTTP-ответа сервера.
static int receive_response_headers(
    int client_fd,
    int remote_fd,
    char *buffer,
    struct response_info *response
)
{
    for (;;) {
        if (response->buffer_length == RESPONSE_BUFFER_SIZE) {
            fprintf(stderr, "Response headers are too large\n");
            return -1;
        }

        ssize_t received = receive_data(
            remote_fd,
            buffer + response->buffer_length,
            RESPONSE_BUFFER_SIZE - response->buffer_length
        );

        if (received == -1) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                send_http_error(
                    client_fd, 504, "Gateway Timeout"
                );

                return RESPONSE_TIMEOUT;
            }

            return -1;
        }

        if (received == 0) {
            return -1;
        }

        response->buffer_length += (size_t)received;

        int result = parse_response_length(
            buffer,
            response->buffer_length,
            &response->header_length,
            &response->content_length,
            &response->has_content_length
        );

        if (result == RESPONSE_HEADERS_INCOMPLETE) {
            continue;
        }

        return result;
    }
}

// Пересылает заголовки и тело ответа клиенту с учётом Content-Length.
static void forward_response_body(
    int client_fd,
    int remote_fd,
    char *buffer,
    const struct response_info *response
)
{
    size_t body_received =
        response->buffer_length - response->header_length;

    if (response->has_content_length
        && body_received > response->content_length) {
        body_received = response->content_length;
    }

    if (send_all(
            client_fd,
            buffer,
            response->header_length + body_received
        ) == -1) {
        return;
    }

    for (;;) {
        size_t available = RESPONSE_BUFFER_SIZE;

        if (response->has_content_length) {
            size_t remaining =
                response->content_length - body_received;

            if (remaining == 0) {
                return;
            }

            if (available > remaining) {
                available = remaining;
            }
        }

        ssize_t received = receive_data(
            remote_fd, buffer, available
        );

        if (received == -1) {
            return;
        }

        if (received == 0) {
            if (response->has_content_length
                && body_received < response->content_length) {
                fprintf(
                    stderr,
                    "Incomplete response body: %zu of %zu bytes\n",
                    body_received,
                    response->content_length
                );
            }

            return;
        }

        if (send_all(
                client_fd, buffer, (size_t)received
            ) == -1) {
            return;
        }

        if (response->has_content_length) {
            body_received += (size_t)received;
        }
    }
}

void forward_get(
    int client_fd,
    const struct destination *destination
)
{
    int remote_fd = connect_to_server(destination);

    if (remote_fd == -1) {
        send_http_error(
            client_fd, HTTP_BAD_GATEWAY, HTTP_BAD_GATEWAY_REASON
        );
        return;
    }

    if (set_socket_timeouts(remote_fd, 120) == -1
        || send_get_request(remote_fd, destination) == -1) {
        send_http_error(
            client_fd, HTTP_BAD_GATEWAY, HTTP_BAD_GATEWAY_REASON
        );
        close(remote_fd);
        return;
    }

    char *buffer = malloc(RESPONSE_BUFFER_SIZE);

    if (buffer == NULL) {
        perror("malloc");
        send_http_error(
            client_fd, HTTP_BAD_GATEWAY, HTTP_BAD_GATEWAY_REASON
        );
        close(remote_fd);
        return;
    }

    struct response_info response = {0};

    int result = receive_response_headers(
        client_fd, remote_fd, buffer, &response
    );

    if (result == 0) {
        forward_response_body(
            client_fd, remote_fd, buffer, &response
        );
    } else if (result == -1) {
        send_http_error(
            client_fd, HTTP_BAD_GATEWAY, HTTP_BAD_GATEWAY_REASON
        );
    }

    free(buffer);
    close(remote_fd);
}
