/*
 * chat_client.c —— 多人在线聊天室 客户端（GTK 3 图形界面，Linux C）
 *
 * 独立收发：GTK 主循环同时处理「界面事件」和「套接字事件」。
 *   g_io_add_watch() 把套接字交给主循环监听（内部用 poll，原理与 select 相同），
 *   服务器有消息到达就回调 on_socket_read()，所以正在输入时也能实时收到消息。
 *
 * 编译：gcc -Wall chat_client.c -o chat_client $(pkg-config --cflags --libs gtk+-3.0)
 * 运行：./chat_client [服务器IP] [端口] [用户名]      三个参数都可省略，在登录窗口里填写
 */
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/select.h>

#define DEFAULT_PORT  "9000"
#define UDP_PORT      9001              /* 自动发现服务器用的 UDP 端口 */
#define BUF_SIZE      2048
#define MAX_USERS     64

/* ---------------- 网络状态 ---------------- */
static int   sock = -1;                 /* 与服务器的 TCP 连接 */
static guint watch_id = 0;              /* 主循环里监听套接字的事件源编号 */
static char  recv_buf[BUF_SIZE];        /* 接收缓冲：按 '\n' 拆分消息 */
static int   recv_len = 0;
static int   logged_in = 0;
static char  my_name[64];
static char  server_desc[96];
static char  users[MAX_USERS][64];      /* 在线成员 */
static int   user_count = 0;

/* ---------------- 界面控件 ---------------- */
static GtkWidget *login_win, *ip_entry, *port_entry, *name_entry, *login_btn, *find_btn, *login_tip;
static GtkWidget *chat_win, *header, *msg_view, *user_list, *user_title;
static GtkWidget *target_combo, *msg_entry, *send_btn, *status_label;
static GtkTextBuffer *msg_buf;

static const char *NAME_COLORS[] = {    /* 用户名配色：按名字哈希选一种 */
    "#1565c0", "#ef6c00", "#7b1fa2", "#00897b", "#c2185b", "#6d4c41", "#3949ab", "#9e7700"
};

static const char *CSS =
    "#login-title { font-size: 22px; font-weight: bold; color: #1f3a5f; }"
    "#login-sub   { color: #6b7a90; }"
    ".tip-error   { color: #d93025; }"
    ".tip-ok      { color: #188038; }"
    "#chat-root   { background-color: #eef2f7; }"
    ".panel       { background-color: #ffffff; border: 1px solid #d5dce8; border-radius: 8px; }"
    ".panel-title { font-weight: bold; color: #1f3a5f; padding: 8px 12px;"
    "               border-bottom: 1px solid #e3e8f0; }"
    ".hint        { color: #8a94a6; font-size: 12px; padding: 6px 12px; }"
    ".status      { color: #6b7a90; font-size: 12px; }"
    "textview, textview text { background-color: #ffffff; }"
    "list         { background-color: #ffffff; }"
    "list row     { padding: 6px 12px; }";

static void on_disconnected(const char *why);

/* ================================ 网络工具 ================================ */

static int send_all(int fd, const char *data, int len)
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

/* 发一行协议消息（自动加 '\n'） */
static void send_cmd(const char *fmt, ...)
{
    char line[BUF_SIZE];
    va_list ap;
    if (sock < 0)
        return;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n > (int)sizeof line - 2)
        n = sizeof line - 2;
    line[n++] = '\n';
    if (send_all(sock, line, n) < 0)
        on_disconnected("发送失败，与服务器的连接已断开");
}

/*
 * 连接服务器：非阻塞 connect + select 等待最多 3 秒，
 * 再用 SO_ERROR 判断是否成功（实训课 GUI 收发的做法），IP 写错时界面不会卡很久。
 */
static int connect_server(const char *host, const char *port, char *err, size_t errsz)
{
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0) {
        snprintf(err, errsz, "服务器地址 %s 无效", host);
        return -1;
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, flags | O_NONBLOCK);

    int rc = connect(s, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc < 0 && errno != EINPROGRESS) {
        snprintf(err, errsz, "连接失败：%s", strerror(errno));
        close(s);
        return -1;
    }
    if (rc < 0) {
        fd_set wset;
        struct timeval tv = { 3, 0 };
        FD_ZERO(&wset);
        FD_SET(s, &wset);
        if (select(s + 1, NULL, &wset, NULL, &tv) <= 0) {
            snprintf(err, errsz, "连接超时：请检查 IP、端口，以及是否在同一个网络下");
            close(s);
            return -1;
        }
        int so_error = 0;
        socklen_t len = sizeof so_error;
        getsockopt(s, SOL_SOCKET, SO_ERROR, &so_error, &len);
        if (so_error != 0) {
            snprintf(err, errsz, "连接失败：%s（服务器启动了吗？）", strerror(so_error));
            close(s);
            return -1;
        }
    }
    fcntl(s, F_SETFL, flags);                     /* 连接成功后恢复阻塞模式 */
    return s;
}

/* ================================ 界面工具 ================================ */

static const char *name_color(const char *name)
{
    if (strcmp(name, my_name) == 0)
        return "#2e7d32";                         /* 自己：绿色 */
    unsigned h = 5381;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        h = h * 33 + *p;
    return NAME_COLORS[h % 8];
}

static void set_tip(const char *text, gboolean error)
{
    GtkStyleContext *ctx = gtk_widget_get_style_context(login_tip);
    gtk_style_context_remove_class(ctx, error ? "tip-ok" : "tip-error");
    gtk_style_context_add_class(ctx, error ? "tip-error" : "tip-ok");
    gtk_label_set_text(GTK_LABEL(login_tip), text);
}

/* 在消息区末尾追加一段文字，tag 为 NULL 表示不加样式 */
static void append(const char *text, const char *tag)
{
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(msg_buf, &end);
    if (tag != NULL)
        gtk_text_buffer_insert_with_tags_by_name(msg_buf, &end, text, -1, tag, NULL);
    else
        gtk_text_buffer_insert(msg_buf, &end, text, -1);
}

/* 用户名带颜色显示：每种颜色一个文字标签 */
static void append_name(const char *name)
{
    const char *color = name_color(name);
    if (gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(msg_buf), color) == NULL)
        gtk_text_buffer_create_tag(msg_buf, color, "foreground", color, "weight", PANGO_WEIGHT_BOLD, NULL);
    append(name, color);
}

typedef enum { M_GROUP, M_PRIVATE, M_JOIN, M_LEAVE, M_SYS, M_NOTICE, M_ERROR, M_HISTORY } MsgKind;

/* 在消息区显示一条消息：[时间] + 不同类型的格式和颜色 */
static void show_message(MsgKind kind, const char *ts, const char *from, const char *to, const char *text)
{
    char buf[BUF_SIZE + 128], now[16];
    if (ts == NULL) {                             /* 本地提示用本机时间 */
        time_t t = time(NULL);
        strftime(now, sizeof now, "%H:%M:%S", localtime(&t));
        ts = now;
    }
    snprintf(buf, sizeof buf, "[%s]  ", ts);
    append(buf, "time");

    switch (kind) {
    case M_GROUP:                                 /* 群聊：名字：内容 */
        append_name(from);
        append("：", NULL);
        append(text, NULL);
        break;
    case M_PRIVATE: {                             /* 私聊：【私聊】A → B：内容 */
        int from_me = strcmp(from, my_name) == 0;
        snprintf(buf, sizeof buf, "【私聊】%s → %s：", from_me ? "我" : from, from_me ? to : "我");
        append(buf, "pm-head");
        append(text, "pm");
        break;
    }
    case M_JOIN:
        snprintf(buf, sizeof buf, "→ %s 进入了聊天室", from);
        append(buf, "join");
        break;
    case M_LEAVE:
        snprintf(buf, sizeof buf, "← %s 离开了聊天室", from);
        append(buf, "leave");
        break;
    case M_SYS:
        snprintf(buf, sizeof buf, "【系统】%s", text);
        append(buf, "sys");
        break;
    case M_NOTICE:
        snprintf(buf, sizeof buf, "【公告】%s", text);
        append(buf, "notice");
        break;
    case M_ERROR:
        snprintf(buf, sizeof buf, "【提示】%s", text);
        append(buf, "error");
        break;
    case M_HISTORY:                               /* 登录前的历史消息：灰色 */
        snprintf(buf, sizeof buf, "%s：%s", from, text);
        append(buf, "history");
        break;
    }
    append("\n", NULL);

    /* 自动滚动到最新一条 */
    GtkTextIter end;
    GtkTextMark *mark = gtk_text_buffer_get_mark(msg_buf, "bottom");
    gtk_text_buffer_get_end_iter(msg_buf, &end);
    gtk_text_buffer_move_mark(msg_buf, mark, &end);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(msg_view), mark);
}

/* 当前选择的私聊对象；返回 NULL 表示群聊（返回值需要 g_free） */
static gchar *current_target(void)
{
    if (gtk_combo_box_get_active(GTK_COMBO_BOX(target_combo)) <= 0)
        return NULL;
    return gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(target_combo));
}

static void update_header(void)
{
    char sub[200];
    snprintf(sub, sizeof sub, "我：%s    服务器：%s    在线 %d 人", my_name, server_desc, user_count);
    gtk_header_bar_set_subtitle(GTK_HEADER_BAR(header), sub);
}

/* 切换群聊 / 私聊对象时，更新输入框提示 */
static void on_target_changed(GtkComboBox *combo, gpointer data)
{
    (void)combo;
    (void)data;
    char tip[160];
    gchar *target = current_target();
    if (target != NULL) {
        snprintf(tip, sizeof tip, "私聊 %s（只有对方能看到），按 Enter 发送", target);
        gtk_entry_set_placeholder_text(GTK_ENTRY(msg_entry), tip);
        snprintf(tip, sizeof tip, "私聊模式：发给 %s    在下拉框选「所有人」返回群聊", target);
    } else {
        gtk_entry_set_placeholder_text(GTK_ENTRY(msg_entry), "输入消息，按 Enter 发送给所有人");
        snprintf(tip, sizeof tip, "群聊模式：发给所有人    双击右侧成员发起私聊，或输入 /w 名字 内容");
    }
    gtk_label_set_text(GTK_LABEL(status_label), tip);
    g_free(target);
}

/* 收到新的在线列表后：刷新成员列表、私聊下拉框和标题 */
static void refresh_users(void)
{
    GList *rows = gtk_container_get_children(GTK_CONTAINER(user_list));
    for (GList *l = rows; l != NULL; l = l->next)
        gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(rows);

    for (int i = 0; i < user_count; i++) {
        int me = strcmp(users[i], my_name) == 0;
        gchar *markup = g_markup_printf_escaped(
            me ? "<span foreground=\"%s\">●</span>  <b>%s</b>  <span foreground=\"#8a94a6\">（我）</span>"
               : "<span foreground=\"%s\">●</span>  <b>%s</b>",
            name_color(users[i]), users[i]);
        GtkWidget *label = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(label), markup);
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        g_free(markup);

        GtkWidget *row = gtk_list_box_row_new();
        gtk_container_add(GTK_CONTAINER(row), label);
        g_object_set_data_full(G_OBJECT(row), "name", g_strdup(users[i]), g_free);
        gtk_list_box_insert(GTK_LIST_BOX(user_list), row, -1);
    }
    gtk_widget_show_all(user_list);

    char title[64];
    snprintf(title, sizeof title, "在线成员（%d）", user_count);
    gtk_label_set_text(GTK_LABEL(user_title), title);
    update_header();

    /* 重建私聊下拉框：第 0 项是「所有人」，后面是除自己以外的成员 */
    gchar *old = current_target();
    int active = 0, idx = 1;
    g_signal_handlers_block_by_func(target_combo, on_target_changed, NULL);
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(target_combo));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(target_combo), "所有人（群聊）");
    for (int i = 0; i < user_count; i++) {
        if (strcmp(users[i], my_name) == 0)
            continue;
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(target_combo), users[i]);
        if (old != NULL && strcmp(old, users[i]) == 0)
            active = idx;
        idx++;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(target_combo), active);
    g_signal_handlers_unblock_by_func(target_combo, on_target_changed, NULL);
    if (old != NULL && active == 0) {
        char tip[128];
        snprintf(tip, sizeof tip, "%s 已下线，已切换回群聊", old);
        show_message(M_ERROR, NULL, NULL, NULL, tip);
    }
    g_free(old);
    on_target_changed(NULL, NULL);
}

/* ============================ 处理服务器消息 ============================ */

/* 从 *p 中切出一个以空格分隔的字段 */
static char *next_field(char **p)
{
    char *s = *p, *sp = strchr(s, ' ');
    if (sp != NULL) {
        *sp = '\0';
        *p = sp + 1;
    } else {
        *p = s + strlen(s);
    }
    return s;
}

static void handle_line(char *line)
{
    char *rest = line;
    char *cmd = next_field(&rest);

    if (strcmp(cmd, "MSG") == 0) {                       /* MSG 时间 发送者 内容 */
        char *ts = next_field(&rest), *from = next_field(&rest);
        show_message(M_GROUP, ts, from, NULL, rest);
    } else if (strcmp(cmd, "PM") == 0) {                 /* PM 时间 发送者 接收者 内容 */
        char *ts = next_field(&rest), *from = next_field(&rest), *to = next_field(&rest);
        show_message(M_PRIVATE, ts, from, to, rest);
        if (strcmp(from, my_name) != 0)
            gtk_window_set_urgency_hint(GTK_WINDOW(chat_win), TRUE);   /* 任务栏提醒 */
    } else if (strcmp(cmd, "JOIN") == 0 || strcmp(cmd, "LEAVE") == 0) {
        char *ts = next_field(&rest), *name = next_field(&rest);
        show_message(cmd[0] == 'J' ? M_JOIN : M_LEAVE, ts, name, NULL, NULL);
    } else if (strcmp(cmd, "USERS") == 0) {              /* USERS 名字1 名字2 ... */
        user_count = 0;
        while (*rest != '\0' && user_count < MAX_USERS) {
            char *name = next_field(&rest);
            if (*name != '\0')
                snprintf(users[user_count++], sizeof users[0], "%s", name);
        }
        refresh_users();
    } else if (strcmp(cmd, "HIST") == 0) {               /* HIST 时间 发送者 内容 */
        char *ts = next_field(&rest), *from = next_field(&rest);
        show_message(M_HISTORY, ts, from, NULL, rest);
    } else if (strcmp(cmd, "SYS") == 0 || strcmp(cmd, "NOTICE") == 0) {
        char *ts = next_field(&rest);
        show_message(cmd[0] == 'S' ? M_SYS : M_NOTICE, ts, NULL, NULL, rest);
    } else if (strcmp(cmd, "ERR") == 0) {
        show_message(M_ERROR, NULL, NULL, NULL, rest);
    } else if (strcmp(cmd, "LOGIN_OK") == 0) {           /* 登录成功：切换到聊天窗口 */
        logged_in = 1;
        gtk_widget_hide(login_win);
        gtk_widget_show_all(chat_win);
        update_header();
        gtk_widget_grab_focus(msg_entry);
    } else if (strcmp(cmd, "LOGIN_FAIL") == 0) {         /* 登录失败（如重名）：显示原因 */
        set_tip(rest, TRUE);
        gtk_widget_set_sensitive(login_btn, TRUE);
        close(sock);
        sock = -1;
    }
}

/* 套接字可读时由 GTK 主循环回调：接收数据并按行拆包 */
static gboolean on_socket_read(GIOChannel *ch, GIOCondition cond, gpointer data)
{
    (void)ch;
    (void)cond;
    (void)data;
    int n = recv(sock, recv_buf + recv_len, BUF_SIZE - 1 - recv_len, 0);
    if (n <= 0) {
        watch_id = 0;
        on_disconnected("与服务器的连接已断开");
        return FALSE;                                    /* 不再监听这个套接字 */
    }
    recv_len += n;

    char *start = recv_buf, *nl;
    while (sock >= 0 && (nl = memchr(start, '\n', recv_buf + recv_len - start)) != NULL) {
        *nl = '\0';
        handle_line(start);
        start = nl + 1;
    }
    if (sock < 0) {                                      /* 登录失败时已关闭连接 */
        recv_len = 0;
        watch_id = 0;
        return FALSE;
    }
    recv_len -= start - recv_buf;
    memmove(recv_buf, start, recv_len);
    if (recv_len >= BUF_SIZE - 1)
        recv_len = 0;
    return TRUE;                                         /* 继续监听 */
}

static void on_disconnected(const char *why)
{
    if (watch_id != 0) {
        g_source_remove(watch_id);
        watch_id = 0;
    }
    if (sock >= 0) {
        close(sock);
        sock = -1;
    }
    recv_len = 0;
    if (logged_in) {                                     /* 聊天中断开：提示并禁用发送 */
        show_message(M_ERROR, NULL, NULL, NULL, why);
        gtk_widget_set_sensitive(msg_entry, FALSE);
        gtk_widget_set_sensitive(send_btn, FALSE);
        gtk_label_set_text(GTK_LABEL(status_label), "连接已断开，请重新启动客户端");
    } else {
        set_tip(why, TRUE);
        gtk_widget_set_sensitive(login_btn, TRUE);
    }
}

/* ================================ 按钮事件 ================================ */

static void on_login_clicked(GtkWidget *w, gpointer data)
{
    (void)w;
    (void)data;
    const char *ip = gtk_entry_get_text(GTK_ENTRY(ip_entry));
    const char *port = gtk_entry_get_text(GTK_ENTRY(port_entry));
    const char *name = gtk_entry_get_text(GTK_ENTRY(name_entry));
    char err[256];

    if (name[0] == '\0' || strchr(name, ' ') != NULL) {
        set_tip("请输入用户名（不能包含空格）", TRUE);
        return;
    }
    set_tip("正在连接服务器……", FALSE);
    while (gtk_events_pending())                         /* 先把提示画出来 */
        gtk_main_iteration();

    if (sock < 0) {
        sock = connect_server(ip, port, err, sizeof err);
        if (sock < 0) {
            set_tip(err, TRUE);
            return;
        }
        GIOChannel *ch = g_io_channel_unix_new(sock);    /* 把套接字交给 GTK 主循环监听 */
        watch_id = g_io_add_watch(ch, G_IO_IN | G_IO_HUP | G_IO_ERR, on_socket_read, NULL);
        g_io_channel_unref(ch);
    }
    snprintf(my_name, sizeof my_name, "%s", name);
    snprintf(server_desc, sizeof server_desc, "%s:%s", ip, port);
    gtk_widget_set_sensitive(login_btn, FALSE);
    set_tip("正在登录……", FALSE);
    send_cmd("LOGIN %s", name);
}

/* 「搜索服务器」：向局域网发送 UDP 广播，服务器收到后单播回复自己的地址 */
static void on_find_clicked(GtkWidget *w, gpointer data)
{
    (void)w;
    (void)data;
    int s = socket(AF_INET, SOCK_DGRAM, 0), on = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);   /* 允许发送广播 */

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(UDP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_BROADCAST);              /* 255.255.255.255 */
    const char *ask = "WHO_IS_CHAT_SERVER";
    sendto(s, ask, strlen(ask), 0, (struct sockaddr *)&addr, sizeof addr);

    fd_set rset;
    struct timeval tv = { 1, 0 };                                /* 最多等 1 秒 */
    FD_ZERO(&rset);
    FD_SET(s, &rset);
    char buf[160], tip[256];
    if (select(s + 1, &rset, NULL, NULL, &tv) > 0) {
        struct sockaddr_in from;
        socklen_t len = sizeof from;
        int n = recvfrom(s, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &len);
        int port = 0, online = 0;
        char host[64] = "";
        if (n > 0) {
            buf[n] = '\0';
            sscanf(buf, "CHAT_SERVER %d %d %63s", &port, &online, host);
        }
        if (port > 0) {
            char port_str[16];
            snprintf(port_str, sizeof port_str, "%d", port);
            gtk_entry_set_text(GTK_ENTRY(ip_entry), inet_ntoa(from.sin_addr));
            gtk_entry_set_text(GTK_ENTRY(port_entry), port_str);
            snprintf(tip, sizeof tip, "找到服务器 %s（%s:%d），当前在线 %d 人",
                     host, inet_ntoa(from.sin_addr), port, online);
            set_tip(tip, FALSE);
            close(s);
            return;
        }
    }
    set_tip("没有找到服务器：请确认服务器已启动，或者手动输入服务器 IP", TRUE);
    close(s);
}

static void on_send_clicked(GtkWidget *w, gpointer data)
{
    (void)w;
    (void)data;
    const char *text = gtk_entry_get_text(GTK_ENTRY(msg_entry));
    if (sock < 0 || text[0] == '\0')
        return;
    gchar *target = current_target();
    if (strncmp(text, "/w ", 3) == 0)
        send_cmd("PM %s", text + 3);                     /* 手动私聊：/w 名字 内容 */
    else if (target != NULL)
        send_cmd("PM %s %s", target, text);              /* 私聊 */
    else
        send_cmd("MSG %s", text);                        /* 群聊 */
    g_free(target);
    gtk_entry_set_text(GTK_ENTRY(msg_entry), "");
}

static gboolean focus_entry(gpointer data)
{
    (void)data;
    gtk_widget_grab_focus(msg_entry);
    gtk_editable_set_position(GTK_EDITABLE(msg_entry), -1);
    return FALSE;
}

/* 双击右侧成员：在下拉框中选中他，进入私聊模式 */
static void on_user_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data)
{
    (void)box;
    (void)data;
    const char *name = g_object_get_data(G_OBJECT(row), "name");
    if (name == NULL || strcmp(name, my_name) == 0)
        return;
    for (int i = 0, idx = 1; i < user_count; i++) {
        if (strcmp(users[i], my_name) == 0)
            continue;
        if (strcmp(users[i], name) == 0) {
            gtk_combo_box_set_active(GTK_COMBO_BOX(target_combo), idx);
            break;
        }
        idx++;
    }
    g_idle_add(focus_entry, NULL);       /* 等双击事件处理完，再把光标放回输入框 */
}

static gboolean on_chat_focus(GtkWidget *w, GdkEvent *e, gpointer data)
{
    (void)e;
    (void)data;
    gtk_window_set_urgency_hint(GTK_WINDOW(w), FALSE);
    return FALSE;
}

static void on_quit(GtkWidget *w, gpointer data)
{
    (void)w;
    (void)data;
    gtk_main_quit();
}

/* ================================ 创建窗口 ================================ */

static GtkWidget *add_class(GtkWidget *w, const char *cls)
{
    gtk_style_context_add_class(gtk_widget_get_style_context(w), cls);
    return w;
}

static void build_login_window(const char *ip, const char *port, const char *name)
{
    login_win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(login_win), "登录 - 多人在线聊天室");
    gtk_window_set_default_size(GTK_WINDOW(login_win), 440, -1);
    gtk_window_set_resizable(GTK_WINDOW(login_win), FALSE);
    g_signal_connect(login_win, "destroy", G_CALLBACK(on_quit), NULL);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(box), 24);
    gtk_container_add(GTK_CONTAINER(login_win), box);

    GtkWidget *title = gtk_label_new("NetChat 多人在线聊天室");
    gtk_widget_set_name(title, "login-title");
    GtkWidget *sub = gtk_label_new("TCP + select 并发服务器 + GTK 3 图形客户端");
    gtk_widget_set_name(sub, "login-sub");
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), sub, FALSE, FALSE, 0);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
    gtk_widget_set_margin_top(grid, 12);
    gtk_box_pack_start(GTK_BOX(box), grid, FALSE, FALSE, 0);

    ip_entry = gtk_entry_new();
    port_entry = gtk_entry_new();
    name_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(ip_entry), ip);
    gtk_entry_set_text(GTK_ENTRY(port_entry), port);
    gtk_entry_set_text(GTK_ENTRY(name_entry), name);
    gtk_entry_set_placeholder_text(GTK_ENTRY(name_entry), "例如：毛嘉博");
    gtk_entry_set_max_length(GTK_ENTRY(name_entry), 10);
    gtk_widget_set_hexpand(ip_entry, TRUE);
    find_btn = gtk_button_new_with_label("搜索服务器");

    gtk_grid_attach(GTK_GRID(grid), gtk_label_new("服务器 IP"), 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ip_entry, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), find_btn, 2, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), gtk_label_new("端口"), 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), port_entry, 1, 1, 2, 1);
    gtk_grid_attach(GTK_GRID(grid), gtk_label_new("用户名"), 0, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), name_entry, 1, 2, 2, 1);

    login_tip = gtk_label_new("填写服务器 IP 和用户名后点击登录");
    gtk_label_set_line_wrap(GTK_LABEL(login_tip), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(login_tip), 36);
    add_class(login_tip, "tip-ok");
    gtk_box_pack_start(GTK_BOX(box), login_tip, FALSE, FALSE, 4);

    login_btn = gtk_button_new_with_label("登  录");
    add_class(login_btn, "suggested-action");
    gtk_box_pack_start(GTK_BOX(box), login_btn, FALSE, FALSE, 0);

    g_signal_connect(login_btn, "clicked", G_CALLBACK(on_login_clicked), NULL);
    g_signal_connect(name_entry, "activate", G_CALLBACK(on_login_clicked), NULL);
    g_signal_connect(find_btn, "clicked", G_CALLBACK(on_find_clicked), NULL);
}

static void build_chat_window(void)
{
    chat_win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(chat_win), 900, 580);
    g_signal_connect(chat_win, "destroy", G_CALLBACK(on_quit), NULL);
    g_signal_connect(chat_win, "focus-in-event", G_CALLBACK(on_chat_focus), NULL);

    header = gtk_header_bar_new();                         /* 标题栏：显示我的名字和在线人数 */
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), "NetChat 多人在线聊天室");
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_window_set_titlebar(GTK_WINDOW(chat_win), header);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_name(root, "chat-root");
    gtk_container_set_border_width(GTK_CONTAINER(root), 10);
    gtk_container_add(GTK_CONTAINER(chat_win), root);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(root), body, TRUE, TRUE, 0);

    /* 左侧：聊天消息 */
    GtkWidget *left = add_class(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), "panel");
    GtkWidget *left_title = add_class(gtk_label_new("聊天消息"), "panel-title");
    gtk_label_set_xalign(GTK_LABEL(left_title), 0);
    msg_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(msg_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(msg_view), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(msg_view), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(msg_view), 12);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(msg_view), 12);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(msg_view), 8);
    gtk_text_view_set_pixels_below_lines(GTK_TEXT_VIEW(msg_view), 6);
    msg_buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(msg_view));
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), msg_view);
    gtk_box_pack_start(GTK_BOX(left), left_title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(left), scroll, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(body), left, TRUE, TRUE, 0);

    /* 消息样式（文字标签） */
    gtk_text_buffer_create_tag(msg_buf, "time", "foreground", "#9aa5b5", NULL);
    gtk_text_buffer_create_tag(msg_buf, "pm-head", "foreground", "#ad1457", "weight", PANGO_WEIGHT_BOLD, NULL);
    gtk_text_buffer_create_tag(msg_buf, "pm", "foreground", "#ad1457", NULL);
    gtk_text_buffer_create_tag(msg_buf, "join", "foreground", "#2e7d32", NULL);
    gtk_text_buffer_create_tag(msg_buf, "leave", "foreground", "#e65100", NULL);
    gtk_text_buffer_create_tag(msg_buf, "sys", "foreground", "#5c6b80", "style", PANGO_STYLE_ITALIC, NULL);
    gtk_text_buffer_create_tag(msg_buf, "notice", "foreground", "#ffffff", "background", "#f29900",
                               "weight", PANGO_WEIGHT_BOLD, NULL);
    gtk_text_buffer_create_tag(msg_buf, "error", "foreground", "#d93025", "weight", PANGO_WEIGHT_BOLD, NULL);
    gtk_text_buffer_create_tag(msg_buf, "history", "foreground", "#9aa5b5", NULL);
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(msg_buf, &end);
    gtk_text_buffer_create_mark(msg_buf, "bottom", &end, FALSE);

    /* 右侧：在线成员 */
    GtkWidget *right = add_class(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), "panel");
    gtk_widget_set_size_request(right, 210, -1);
    user_title = add_class(gtk_label_new("在线成员（0）"), "panel-title");
    gtk_label_set_xalign(GTK_LABEL(user_title), 0);
    user_list = gtk_list_box_new();
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(user_list), FALSE);   /* 双击才发起私聊 */
    g_signal_connect(user_list, "row-activated", G_CALLBACK(on_user_activated), NULL);
    GtkWidget *uscroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(uscroll), user_list);
    GtkWidget *hint = add_class(gtk_label_new("双击成员即可私聊"), "hint");
    gtk_box_pack_start(GTK_BOX(right), user_title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(right), uscroll, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(right), hint, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), right, FALSE, FALSE, 0);

    /* 底部：发送对象 + 输入框 + 发送按钮 */
    GtkWidget *bottom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    target_combo = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(target_combo), "所有人（群聊）");
    gtk_combo_box_set_active(GTK_COMBO_BOX(target_combo), 0);
    msg_entry = gtk_entry_new();
    gtk_entry_set_max_length(GTK_ENTRY(msg_entry), 500);
    g_object_set(msg_entry, "truncate-multiline", TRUE, NULL);
    gtk_widget_set_hexpand(msg_entry, TRUE);
    send_btn = add_class(gtk_button_new_with_label("  发送  "), "suggested-action");
    gtk_box_pack_start(GTK_BOX(bottom), gtk_label_new("发送给"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bottom), target_combo, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bottom), msg_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(bottom), send_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), bottom, FALSE, FALSE, 0);

    status_label = add_class(gtk_label_new(""), "status");
    gtk_label_set_xalign(GTK_LABEL(status_label), 0);
    gtk_box_pack_start(GTK_BOX(root), status_label, FALSE, FALSE, 0);

    g_signal_connect(target_combo, "changed", G_CALLBACK(on_target_changed), NULL);
    g_signal_connect(msg_entry, "activate", G_CALLBACK(on_send_clicked), NULL);   /* Enter 发送 */
    g_signal_connect(send_btn, "clicked", G_CALLBACK(on_send_clicked), NULL);
    on_target_changed(NULL, NULL);
}

static gboolean auto_login(gpointer data)
{
    (void)data;
    on_login_clicked(NULL, NULL);
    return FALSE;
}

int main(int argc, char *argv[])
{
    gtk_init(&argc, &argv);

    GtkCssProvider *css = gtk_css_provider_new();          /* 用 CSS 美化界面 */
    gtk_css_provider_load_from_data(css, CSS, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    build_login_window(argc > 1 ? argv[1] : "127.0.0.1", argc > 2 ? argv[2] : DEFAULT_PORT,
                       argc > 3 ? argv[3] : "");
    build_chat_window();
    gtk_widget_show_all(login_win);
    if (argc > 3)                                          /* 命令行给了用户名：自动登录 */
        g_idle_add(auto_login, NULL);

    gtk_main();                                            /* 进入 GTK 主循环 */

    if (sock >= 0) {
        send_all(sock, "QUIT\n", 5);
        close(sock);
    }
    return 0;
}
