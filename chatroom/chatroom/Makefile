# 多人在线聊天室 —— 编译脚本
#   make         同时编译服务器和客户端
#   make clean   删除编译结果和日志
# 客户端需要 GTK 3 开发库：sudo apt install build-essential pkg-config libgtk-3-dev

CC     = gcc
CFLAGS = -Wall -O2
GTK    = $(shell pkg-config --cflags --libs gtk+-3.0)

all: chat_server chat_client

chat_server: chat_server.c
	$(CC) $(CFLAGS) chat_server.c -o chat_server

chat_client: chat_client.c
	$(CC) $(CFLAGS) chat_client.c -o chat_client $(GTK)

clean:
	rm -f chat_server chat_client chat_server.log

.PHONY: all clean
