/* profilecheck: validates a profile file with the same code the analysis
 * uses, so the web GUI (or anyone) can check a file before putting it in
 * place. The validator in profile.c is the authority; nothing else should
 * decide what a legal profile is.
 *
 *   profilecheck FILE            check FILE ("-" reads stdin)
 *   profilecheck --expect-name NAME FILE
 *                                also require name=NAME (the file stem)
 *
 * Exit 0 and prints "ok" if valid. Exit 1 and prints
 * "profilecheck: FILE: <reason>" to stderr if not. Exit 2 on bad usage. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "profile.h"

int main(int argc, char **argv)
{
    const char *expect = NULL, *file;
    char text[PROFILE_MAX_BYTES + 1], err[PROFILE_ERR_MAX];
    struct profile p;
    size_t got = 0;
    int fd;

    if (argc == 4 && strcmp(argv[1], "--expect-name") == 0) {
        expect = argv[2];
        file = argv[3];
    } else if (argc == 2) {
        file = argv[1];
    } else {
        fprintf(stderr, "usage: profilecheck [--expect-name NAME] FILE|-\n");
        return 2;
    }

    if (strcmp(file, "-") == 0) {
        fd = STDIN_FILENO;
    } else {
        fd = open(file, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            fprintf(stderr, "profilecheck: %s: %s\n", file, strerror(errno));
            return 1;
        }
    }
    while (got < sizeof(text)) {
        ssize_t n = read(fd, text + got, sizeof(text) - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "profilecheck: %s: read: %s\n", file, strerror(errno));
            return 1;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    if (fd != STDIN_FILENO && close(fd) != 0) {
        fprintf(stderr, "profilecheck: %s: close: %s\n", file, strerror(errno));
        return 1;
    }
    if (profile_parse(text, got, &p, err, sizeof(err)) != 0) {
        fprintf(stderr, "profilecheck: %s: %s\n", file, err);
        return 1;
    }
    if (expect && strcmp(p.name, expect) != 0) {
        fprintf(stderr, "profilecheck: %s: name=%s but expected %s\n", file, p.name, expect);
        return 1;
    }
    puts("ok");
    return 0;
}
