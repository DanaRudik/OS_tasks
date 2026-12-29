#ifndef PARSER_H
#define PARSER_H

#include <stddef.h>

struct destination {
    char host[256];
    char port[8];
    char path[8192];
};

int parse_port(const char *text);

int parse_destination(
    const char *target,
    size_t target_length,
    struct destination *destination
);

int parse_response_length(
    const char *buffer,
    size_t buffer_length,
    size_t *header_length,
    size_t *content_length,
    int *has_content_length
);

#endif
