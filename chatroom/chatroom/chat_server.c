/*
 * chat_server.c —— 多人在线聊天室 服务器（Linux C）
 *
 * 并发方式：select() I/O 多路复用（课件第七讲「使用 select() 的并发服务器」）
 *   readfds 保存所有要监听的描述符，每轮复制到 tempfds 再交给 select()。
 *   一个进程同时监听：TCP 监听套接字、所有客户端连接、UDP 发现套接字、键盘输入。
 *
 * 应用层协议：TCP 文本行协议，UTF-8 编码，每条消息以 '\n' 结尾
 *   客户端 -> 服务器：LOGIN 用户名 | MSG 内容 | PM 对方 内容 | LIST | QUIT
 *   服务器 -> 客户端：LOGIN_OK / LOGIN_FAIL / MSG / PM / JOIN / LEAVE / USERS / HIST / SYS / NOTICE / ERR
 *
 * 编译：gcc -Wall chat_server.c -o chat_server
 * 运行：./chat_server [端口]        默认 TCP 9000，UDP 9001 用于局域网自动发现服务器
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/select.h>

#define TCP_PORT     9000              /* 聊天用 TCP 端口 */
#define UDP_PORT     9001              /* 自动发现服务器用 UDP 端口 */
#define NAME_LEN     30                /* 用户名最多 30 字节（约 10 个汉字） */
#define BUF_SIZE     2048              /* 单条消息缓冲大小 */
#define HISTORY_MAX  10                /* 新用户登录后补发最近 10 条群聊 */
#define LOG_FILE     "chat_server.log"

typedef struct {
    int  used;                         /* 这个描述符是否是一个客户端连接 */
    int  logged_in;                    /* 是否已经登录 */
    char name[NAME_LEN + 1];           /* 用户名 */
    char ip[INET_ADDRSTRLEN];          /* 客户端 IP 和端口 */
    int  port;
    char buf[BUF_SIZE];                /* 接收缓冲：拼接半包、拆分粘包 */
    int  len;
} Client;

static Client clients[FD_SETSIZE];     /* 下标就是套接字描述符 fd */
static fd_set readfds, tempfds;        /* readfds：要监听的集合；tempfds：每轮的副本 */
static int    fd_max;
static int    serv_sock, udp_sock = -1, tcp_port = TCP_PORT;
static volatile sig_atomic_t running = 1;
static FILE  *log_fp;
static char   history[HISTORY_MAX][BUF_SIZE + 64];
static int    hist_count, hist_next;

/* ============================== 工具函数 ============================== */

static void now_str(char *buf, size_t size)            /* 当前时间 HH:MM:SS */
{
    time_t t = time(NULL);
    strftime(buf, size, "%H:%M:%S", localtime(&t));
}

static void log_msg(const char *fmt, ...)               /* 屏幕输出 + 写日志文件 */
{
    char ts[16], msg[BUF_SIZE + 256];
    va_list ap;
    now_str(ts, sizeof ts);
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    printf("[%s] %s\n", ts, msg);
    fflush(stdout);
    if (log_fp != NULL) {
        fprintf(log_fp, "[%s] %s\n", ts, msg);
        fflush(log_fp);
    }
}

static int send_all(int fd, const char *data, int len)  /* send 可能只发一部分，循环发完 */
{
    while (len > 0) {
        int n = send(fd, data, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        data += n;
        len -= n;
    }
    return 0;
}

static int make_line(char *line, int size, const char *fmt, va_list ap)
{
    int n = vsnprintf(line, size - 1, fmt, ap);
    if (n < 0)
        return -1;
    if (n > size - 2)
        n = size - 2;
    line[n++] = '\n';                                   /* 每条消息以换行结尾 */
    return n;
}

/* 给一个客户端发一行消息；发送失败就 shutdown，下一轮 select 读到 0 时统一清理 */
static void send_line(int fd, const char *fmt, ...)
{
    char line[BUF_SIZE + 256];
    va_list ap;
    va_start(ap, fmt);
    int n = make_line(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0 && send_all(fd, line, n) < 0)
        shutdown(fd, SHUT_RDWR);
}

/* 群发给所有已登录的用户；except_fd 不为 -1 时跳过这个人 */
static void broadcast(int except_fd, const char *fmt, ...)
{
    char line[BUF_SIZE + 256];
    va_list ap;
    va_start(ap, fmt);
    int n = make_line(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    for (int fd = 0; fd <= fd_max; fd++)
        if (clients[fd].logged_in && fd != except_fd && send_all(fd, line, n) < 0)
            shutdown(fd, SHUT_RDWR);
}

static int online_count(void)
{
    int n = 0;
    for (int fd = 0; fd <= fd_max; fd++)
        if (clients[fd].logged_in)
            n++;
    return n;
}

static int find_user(const char *name)                  /* 按用户名找 fd，找不到返回 -1 */
{
    for (int fd = 0; fd <= fd_max; fd++)
        if (clients[fd].logged_in && strcasecmp(clients[fd].name, name) == 0)
            return fd;
    return -1;
}

/* 在线列表：USERS 名字1 名字2 ...；to_fd 为 -1 表示发给所有人 */
static void send_user_list(int to_fd)
{
    char line[BUF_SIZE] = "USERS";
    int len = 5;
    for (int fd = 0; fd <= fd_max && len < BUF_SIZE - NAME_LEN - 2; fd++)
        if (clients[fd].logged_in)
            len += snprintf(line + len, sizeof line - len, " %s", clients[fd].name);
    if (to_fd >= 0)
        send_line(to_fd, "%s", line);
    else
        broadcast(-1, "%s", line);
}

static void add_history(const char *ts, const char *from, const char *text)
{
    snprintf(history[hist_next], sizeof history[0], "HIST %s %s %.*s", ts, from, BUF_SIZE - 64, text);
    hist_next = (hist_next + 1) % HISTORY_MAX;
    if (hist_count < HISTORY_MAX)
        hist_count++;
}

static void send_history(int fd)
{
    int start = (hist_next - hist_count + HISTORY_MAX) % HISTORY_MAX;
    for (int i = 0; i < hist_count; i++)
        send_line(fd, "%s", history[(start + i) % HISTORY_MAX]);
}

/* ============================ 连接管理 ============================ */

static void accept_client(void)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    int fd = accept(serv_sock, (struct sockaddr *)&addr, &len);
    if (fd < 0)
        return;
    if (fd >= FD_SETSIZE) {
        close(fd);
        return;
    }
    /* 套接字选项 SO_SNDTIMEO：对方长时间不接收时 send 最多等 2 秒，服务器不会被卡住 */
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    Client *c = &clients[fd];
    memset(c, 0, sizeof *c);
    c->used = 1;
    inet_ntop(AF_INET, &addr.sin_addr, c->ip, sizeof c->ip);
    c->port = ntohs(addr.sin_port);

    FD_SET(fd, &readfds);                               /* 加入监听集合 */
    if (fd > fd_max)
        fd_max = fd;
    log_msg("[连接] %s:%d 已连接（fd=%d），等待登录", c->ip, c->port, fd);
}

static void close_client(int fd, const char *reason)
{
    Client *c = &clients[fd];
    int was_logged = c->logged_in;
    char name[NAME_LEN + 1];
    snprintf(name, sizeof name, "%s", c->name);

    FD_CLR(fd, &readfds);                               /* 从监听集合中移除 */
    FD_CLR(fd, &tempfds);
    close(fd);
    memset(c, 0, sizeof *c);

    if (was_logged) {
        char ts[16];
        now_str(ts, sizeof ts);
        broadcast(-1, "LEAVE %s %s", ts, name);          /* 通知其他人：有人退出 */
        send_user_list(-1);                              /* 更新所有人的在线列表 */
        log_msg("[离开] %s %s，当前在线 %d 人", name, reason, online_count());
    } else {
        log_msg("[断开] fd=%d 未登录就断开了", fd);
    }
}

/* ============================ 处理客户端命令 ============================ */

static void do_login(int fd, char *name)
{
    Client *c = &clients[fd];
    char ts[16];

    if (c->logged_in) {
        send_line(fd, "ERR 你已经登录了");
        return;
    }
    if (name[0] == '\0' || strchr(name, ' ') != NULL) {
        send_line(fd, "LOGIN_FAIL 用户名不能为空，也不能包含空格");
        return;
    }
    if (strlen(name) > NAME_LEN) {
        send_line(fd, "LOGIN_FAIL 用户名太长（最多 %d 字节，约 10 个汉字）", NAME_LEN);
        return;
    }
    if (find_user(name) >= 0) {                          /* 重名检查 */
        send_line(fd, "LOGIN_FAIL 用户名“%s”已被占用，请换一个", name);
        log_msg("[重名] %s:%d 想使用用户名 %s，已拒绝", c->ip, c->port, name);
        return;
    }

    snprintf(c->name, sizeof c->name, "%s", name);
    c->logged_in = 1;
    now_str(ts, sizeof ts);
    send_line(fd, "LOGIN_OK %s", c->name);
    send_line(fd, "SYS %s 欢迎 %s 进入聊天室，当前在线 %d 人", ts, c->name, online_count());
    send_history(fd);                                   /* 补发最近的聊天记录 */
    broadcast(fd, "JOIN %s %s", ts, c->name);            /* 通知其他人：有人加入 */
    send_user_list(-1);                                  /* 所有人更新在线列表 */
    log_msg("[登录] %s（%s:%d），当前在线 %d 人", c->name, c->ip, c->port, online_count());
}

static void do_group_msg(int fd, char *text)
{
    char ts[16];
    if (text[0] == '\0')
        return;
    now_str(ts, sizeof ts);
    broadcast(-1, "MSG %s %s %s", ts, clients[fd].name, text);   /* 发给所有在线成员 */
    add_history(ts, clients[fd].name, text);
    log_msg("[群聊] %s：%s", clients[fd].name, text);
}

static void do_private_msg(int fd, char *args)
{
    char ts[16];
    char *text = strchr(args, ' ');
    if (text == NULL || text[1] == '\0') {
        send_line(fd, "ERR 私聊格式：PM 对方用户名 内容");
        return;
    }
    *text++ = '\0';

    int to = find_user(args);
    if (to < 0) {                                        /* 接收者不存在 */
        send_line(fd, "ERR 用户“%s”不存在或已下线，私聊没有发送", args);
        log_msg("[私聊] %s -> %s 失败：用户不存在", clients[fd].name, args);
        return;
    }
    if (to == fd) {
        send_line(fd, "ERR 不能给自己发私聊");
        return;
    }
    now_str(ts, sizeof ts);
    send_line(to, "PM %s %s %s %s", ts, clients[fd].name, clients[to].name, text);  /* 只发给接收者 */
    send_line(fd, "PM %s %s %s %s", ts, clients[fd].name, clients[to].name, text);  /* 回显给发送者 */
    log_msg("[私聊] %s -> %s：%s", clients[fd].name, clients[to].name, text);
}

/* 解析一行命令：命令名 + 空格 + 参数 */
static void process_line(int fd, char *line)
{
    char *arg = strchr(line, ' ');
    if (arg != NULL)
        *arg++ = '\0';
    else
        arg = line + strlen(line);
    for (char *p = arg; *p; p++)                         /* 过滤控制字符 */
        if ((unsigned char)*p < 0x20)
            *p = ' ';

    if (strcmp(line, "LOGIN") == 0)
        do_login(fd, arg);
    else if (strcmp(line, "QUIT") == 0)
        close_client(fd, "主动退出");
    else if (!clients[fd].logged_in)
        send_line(fd, "ERR 请先登录");
    else if (strcmp(line, "MSG") == 0)
        do_group_msg(fd, arg);
    else if (strcmp(line, "PM") == 0)
        do_private_msg(fd, arg);
    else if (strcmp(line, "LIST") == 0)
        send_user_list(fd);
    else
        send_line(fd, "ERR 未知命令 %s", line);
}

/* 客户端套接字可读：接收数据，按 '\n' 拆成一条条消息 */
static void handle_client(int fd)
{
    Client *c = &clients[fd];
    int n = recv(fd, c->buf + c->len, BUF_SIZE - 1 - c->len, 0);
    if (n <= 0) {                                        /* 0：对方关闭；<0：连接出错 */
        close_client(fd, n == 0 ? "断开连接" : "连接异常");
        return;
    }
    c->len += n;

    /* 粘包：一次可能收到多条；半包：最后一条可能不完整，留到下次 */
    char *start = c->buf, *nl;
    while (c->used && (nl = memchr(start, '\n', c->buf + c->len - start)) != NULL) {
        *nl = '\0';
        if (nl > start && nl[-1] == '\r')
            nl[-1] = '\0';
        process_line(fd, start);
        start = nl + 1;
    }
    if (!c->used)                                        /* 处理过程中客户端已退出 */
        return;
    c->len -= start - c->buf;
    memmove(c->buf, start, c->len);
    if (c->len >= BUF_SIZE - 1) {                        /* 一行太长，丢弃 */
        c->len = 0;
        send_line(fd, "ERR 消息太长");
    }
}

/* UDP 套接字可读：回答局域网里「谁是聊天服务器」的广播询问 */
static void handle_udp(void)
{
    char buf[128], reply[128], host[64] = "server";
    struct sockaddr_in from;
    socklen_t len = sizeof from;
    int n = recvfrom(udp_sock, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &len);
    if (n <= 0)
        return;
    buf[n] = '\0';
    if (strncmp(buf, "WHO_IS_CHAT_SERVER", 18) != 0)
        return;
    gethostname(host, sizeof host - 1);
    int m = snprintf(reply, sizeof reply, "CHAT_SERVER %d %d %s", tcp_port, online_count(), host);
    sendto(udp_sock, reply, m, 0, (struct sockaddr *)&from, len);   /* 单播回复给询问的客户端 */
    log_msg("[发现] %s 在搜索服务器，已回复", inet_ntoa(from.sin_addr));
}

/* 键盘可读：服务器管理员输入的命令 */
static void handle_console(void)
{
    char line[BUF_SIZE], ts[16];
    if (fgets(line, sizeof line, stdin) == NULL) {       /* 没有键盘输入（如后台运行） */
        FD_CLR(0, &readfds);
        return;
    }
    line[strcspn(line, "\r\n")] = '\0';
    now_str(ts, sizeof ts);

    if (line[0] == '\0') {
        return;
    } else if (strcmp(line, "/list") == 0) {
        printf("当前在线 %d 人：\n", online_count());
        for (int fd = 0; fd <= fd_max; fd++)
            if (clients[fd].logged_in)
                printf("  fd=%-3d %15s:%-6d %s\n", fd, clients[fd].ip, clients[fd].port, clients[fd].name);
    } else if (strncmp(line, "/kick ", 6) == 0) {
        int fd = find_user(line + 6);
        if (fd < 0) {
            printf("没有这个用户：%s\n", line + 6);
            return;
        }
        send_line(fd, "SYS %s 你已被管理员移出聊天室", ts);
        close_client(fd, "被管理员移出");
    } else if (strcmp(line, "/quit") == 0) {
        running = 0;
    } else {                                             /* 其它文字作为公告发给所有人 */
        broadcast(-1, "NOTICE %s %s", ts, line);
        log_msg("[公告] %s", line);
    }
}

/* ================================ 主程序 ================================ */

static void error_handling(const char *msg)
{
    perror(msg);
    exit(1);
}

static void on_sigint(int sig)
{
    (void)sig;
    running = 0;                                         /* Ctrl+C：通知所有人后再关闭 */
}

static void print_banner(void)
{
    struct ifaddrs *ifs;
    printf("================ 多人在线聊天室 服务器 ================\n");
    printf("TCP 端口 %d（聊天）  UDP 端口 %d（自动发现）\n", tcp_port, UDP_PORT);
    printf("本机 IP（组员客户端连接这个地址）：\n");
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs *p = ifs; p != NULL; p = p->ifa_next) {
            if (p->ifa_addr == NULL || p->ifa_addr->sa_family != AF_INET)
                continue;
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, ip, sizeof ip);
            if (strcmp(ip, "127.0.0.1") != 0)
                printf("    %s   （网卡 %s）\n", ip, p->ifa_name);
        }
        freeifaddrs(ifs);
    }
    printf("控制台：/list 查看在线  /kick 用户名 踢人  /quit 关闭  其它文字=发公告\n");
    printf("=======================================================\n");
    fflush(stdout);
}

int main(int argc, char *argv[])
{
    struct sockaddr_in addr;
    int on = 1;

    if (argc > 1)
        tcp_port = atoi(argv[1]);
    signal(SIGPIPE, SIG_IGN);                            /* 对方已断开时 send 不会让程序退出 */
    signal(SIGINT, on_sigint);

    /* 1. TCP 监听套接字：socket -> setsockopt -> bind -> listen */
    serv_sock = socket(PF_INET, SOCK_STREAM, 0);
    if (serv_sock == -1)
        error_handling("socket() error");
    setsockopt(serv_sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);   /* 重启后可立即绑定原端口 */
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(tcp_port);
    if (bind(serv_sock, (struct sockaddr *)&addr, sizeof addr) == -1)
        error_handling("bind() error");
    if (listen(serv_sock, 10) == -1)
        error_handling("listen() error");

    /* 2. UDP 发现套接字：绑定 9001，接收客户端的广播询问 */
    udp_sock = socket(PF_INET, SOCK_DGRAM, 0);
    addr.sin_port = htons(UDP_PORT);
    if (udp_sock >= 0 && bind(udp_sock, (struct sockaddr *)&addr, sizeof addr) == -1) {
        perror("UDP bind() error（自动发现功能不可用）");
        close(udp_sock);
        udp_sock = -1;
    }

    /* 3. 把要监听的描述符加入 readfds */
    FD_ZERO(&readfds);
    FD_SET(0, &readfds);                                 /* 标准输入（键盘） */
    FD_SET(serv_sock, &readfds);
    fd_max = serv_sock;
    if (udp_sock >= 0) {
        FD_SET(udp_sock, &readfds);
        if (udp_sock > fd_max)
            fd_max = udp_sock;
    }

    log_fp = fopen(LOG_FILE, "a");
    print_banner();
    log_msg("[启动] 服务器已启动，等待客户端连接");

    /* 4. select 主循环 */
    while (running) {
        tempfds = readfds;                               /* select 会修改集合，每轮用副本 */
        if (select(fd_max + 1, &tempfds, NULL, NULL, NULL) == -1) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (int fd = 0; fd <= fd_max; fd++) {
            if (!FD_ISSET(fd, &tempfds))
                continue;
            if (fd == serv_sock)
                accept_client();                         /* 新的连接请求 */
            else if (fd == udp_sock)
                handle_udp();                            /* 广播询问 */
            else if (fd == 0)
                handle_console();                        /* 管理员输入 */
            else
                handle_client(fd);                       /* 客户端发来消息 */
        }
    }

    /* 5. 关闭服务器：通知所有客户端 */
    char ts[16];
    now_str(ts, sizeof ts);
    broadcast(-1, "NOTICE %s 服务器已关闭，感谢使用", ts);
    for (int fd = 0; fd <= fd_max; fd++)
        if (clients[fd].used)
            close(fd);
    close(serv_sock);
    if (udp_sock >= 0)
        close(udp_sock);
    log_msg("[关闭] 服务器已关闭");
    if (log_fp != NULL)
        fclose(log_fp);
    return 0;
}
