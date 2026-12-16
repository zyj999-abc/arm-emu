#!/usr/bin/env python3
"""w10 实验：宿主 UDP echo（127.0.0.1:9999），日志落 build/w10-udp.log。"""
import socket

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", 9999))
while True:
    data, addr = s.recvfrom(2048)
    with open("build/w10-udp.log", "ab") as f:
        f.write(b"RX %r from %r\n" % (data, addr))
    s.sendto(b"W10-UDP-ECHO:" + data, addr)
