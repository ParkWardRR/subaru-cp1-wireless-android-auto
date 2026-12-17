#ifndef SUBARU_AA_WIFI_COMMON_H
#define SUBARU_AA_WIFI_COMMON_H

#include <sys/socket.h>
#include <sys/un.h>
#include <string.h>
#include <unistd.h>

#define WIFI_SOCK_PATH  "/tmp/subaru-aa-wifi.sock"
#define AA_TCP_PORT     5277

// Send a file descriptor over a Unix socket (SCM_RIGHTS).
// Returns 0 on success, -1 on error.
static inline int send_fd(int unix_fd, int fd_to_send) {
    char buf[1] = {'F'};
    struct iovec iov = { .iov_base = buf, .iov_len = 1 };
    union {
        struct cmsghdr cm;
        char control[CMSG_SPACE(sizeof(int))];
    } ctrl;
    memset(&ctrl, 0, sizeof(ctrl));

    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.control;
    msg.msg_controllen = sizeof(ctrl.control);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type  = SCM_RIGHTS;
    cmsg->cmsg_len   = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));

    return sendmsg(unix_fd, &msg, 0) >= 0 ? 0 : -1;
}

// Receive a file descriptor over a Unix socket (SCM_RIGHTS).
// Returns the received fd, or -1 on error.
static inline int recv_fd(int unix_fd) {
    char buf[1];
    struct iovec iov = { .iov_base = buf, .iov_len = 1 };
    union {
        struct cmsghdr cm;
        char control[CMSG_SPACE(sizeof(int))];
    } ctrl;
    memset(&ctrl, 0, sizeof(ctrl));

    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.control;
    msg.msg_controllen = sizeof(ctrl.control);

    if (recvmsg(unix_fd, &msg, 0) <= 0)
        return -1;

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
        return -1;

    int fd;
    memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
    return fd;
}

#endif
