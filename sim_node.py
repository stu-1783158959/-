#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
智慧寝室 —— 模拟 ESP32 节点
============================================================
用途：在硬件到货前，用 Python 模拟 room1 / room2 两个节点，
      验证网关的 UDP发现、TCP注册、数据上报、心跳、阈值控制。

依赖：仅 Python3 标准库，无需 pip install。

用法：
    python3 sim_node.py room1 10.217.38.95
    python3 sim_node.py room2 10.217.38.95
    （第二个参数是网关IP，不填默认 127.0.0.1）

协议：与 protocol.h 完全一致（小端序）
    帧头 8字节: <H B B H H>  magic version type length checksum
    数据载荷 23字节: <16s h H H B>  dev_id temp humidity smoke alarm
"""

import socket
import struct
import sys
import time
import threading
import random

# ================= 协议常量（必须与 protocol.h 一致）=================
MAGIC = 0xA5A5
VERSION = 1
DEV_ID_LEN = 16
HDR_FMT = '<HBBHH'          # 小端: magic,version,type,length,checksum
HDR_SIZE = 8

MSG_DISCOVER     = 1
MSG_DISCOVER_RSP = 2
MSG_REGISTER     = 3
MSG_REGISTER_ACK = 4
MSG_DATA         = 5
MSG_HEARTBEAT    = 6
MSG_CTRL         = 7
MSG_CTRL_ACK     = 8

UDP_PORT = 8888       # 节点监听网关广播的端口
UDP_ACK_PORT = 8890   # 网关接收应答的端口(把应答发到这里)
TCP_PORT = 8889


def checksum(buf: bytes) -> int:
    return sum(buf) & 0xFFFF


def pack_msg(msg_type: int, payload: bytes = b'') -> bytes:
    """按协议组包"""
    header = struct.pack(HDR_FMT, MAGIC, VERSION, msg_type, len(payload), 0)
    packet = header + payload
    cs = checksum(packet)
    return packet[:6] + struct.pack('<H', cs) + packet[8:]


def parse_frames(buf: bytearray):
    """
    从缓冲区拆出完整帧（处理粘包/半包），返回 (帧列表, 剩余缓冲)
    """
    frames = []
    while len(buf) >= HDR_SIZE:
        magic, ver, mtype, length, cs = struct.unpack(HDR_FMT, buf[:HDR_SIZE])
        if magic != MAGIC:
            buf.pop(0)          # 魔数错误, 滑动1字节重新同步
            continue
        frame_len = HDR_SIZE + length
        if len(buf) < frame_len:
            break               # 半包, 等下次
        frame = bytes(buf[:frame_len])
        if checksum(frame) == cs:
            frames.append((mtype, frame[HDR_SIZE:frame_len]))
        del buf[:frame_len]
    return frames, buf


class SimNode:
    def __init__(self, dev_id: str, gateway_ip: str):
        self.dev_id = dev_id
        self.gateway_ip = gateway_ip
        self.dev_bytes = dev_id.encode()[:DEV_ID_LEN].ljust(DEV_ID_LEN, b'\0')
        self.running = True
        self.tcp_sock = None
        self.rxbuf = bytearray()

    # ---------- UDP: 监听网关广播并应答 ----------
    def udp_loop(self):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            sock.bind(('0.0.0.0', UDP_PORT))
        except OSError:
            # 本机同时跑多个模拟节点时8888会被占用, 属正常现象;
            # 真实硬件每个ESP32是独立设备, 不存在此问题。UDP发现失败不影响TCP主链路。
            print(f'[{self.dev_id}] UDP {UDP_PORT} 被占用, 跳过发现(不影响TCP主链路)')
            sock.close()
            return
        print(f'[{self.dev_id}] UDP监听 {UDP_PORT} 等待网关广播...')
        while self.running:
            try:
                data, peer = sock.recvfrom(2048)
            except OSError:
                break
            frames, _ = parse_frames(bytearray(data))
            for mtype, _payload in frames:
                if mtype == MSG_DISCOVER:
                    rsp = pack_msg(MSG_DISCOVER_RSP, self.dev_bytes)
                    # 应答发往网关的固定应答端口8890(而非广播源端口)
                    ack_target = (peer[0], UDP_ACK_PORT)
                    sock.sendto(rsp, ack_target)
                    print(f'[{self.dev_id}] 应答UDP发现 -> {ack_target[0]}:{UDP_ACK_PORT}')
        sock.close()

    # ---------- TCP: 接收网关下发的控制指令 ----------
    def tcp_recv_loop(self):
        while self.running and self.tcp_sock:
            try:
                data = self.tcp_sock.recv(2048)
            except OSError:
                break
            if not data:
                print(f'[{self.dev_id}] 网关断开连接')
                self.running = False
                break
            self.rxbuf.extend(data)
            frames, self.rxbuf = parse_frames(self.rxbuf)
            for mtype, payload in frames:
                if mtype == MSG_REGISTER_ACK:
                    print(f'[{self.dev_id}] 注册成功')
                elif mtype == MSG_CTRL:
                    mask = payload[DEV_ID_LEN] if len(payload) > DEV_ID_LEN else 0
                    acts = []
                    if mask & 0x01: acts.append('风扇')
                    if mask & 0x02: acts.append('灯光')
                    if mask & 0x04: acts.append('蜂鸣器')
                    print(f'[{self.dev_id}] *** 收到控制指令 mask=0x{mask:02x} -> {",".join(acts)}开 ***')
                    ack = pack_msg(MSG_CTRL_ACK, payload)
                    self.tcp_sock.sendall(ack)

    # ---------- 主逻辑 ----------
    def run(self):
        # 启动 UDP 线程
        threading.Thread(target=self.udp_loop, daemon=True).start()

        # 建立 TCP 连接
        try:
            self.tcp_sock = socket.create_connection(
                (self.gateway_ip, TCP_PORT), timeout=5)
        except OSError as e:
            print(f'[{self.dev_id}] 连接网关失败: {e}')
            return
        print(f'[{self.dev_id}] 已连接网关 {self.gateway_ip}:{TCP_PORT}')

        threading.Thread(target=self.tcp_recv_loop, daemon=True).start()

        # 注册
        self.tcp_sock.sendall(pack_msg(MSG_REGISTER, self.dev_bytes))
        print(f'[{self.dev_id}] 已发送注册请求')

        # 循环: 上报数据 + 心跳
        tick = 0
        while self.running:
            # 模拟温湿度(18~32℃)与烟雾(偶尔超阈值触发报警)
            temp = round(random.uniform(20.0, 29.0), 1)
            hum = round(random.uniform(45.0, 75.0), 1)
            smoke = random.randint(80, 400)
            if tick % 8 == 7:               # 每8次制造一次超阈值
                temp = 33.5
                smoke = 780
            alarm = 1 if (temp > 30.0 or smoke > 600) else 0

            payload = struct.pack(
                '<16shHHB',
                self.dev_bytes,
                int(temp * 10), int(hum * 10), smoke, alarm)
            self.tcp_sock.sendall(pack_msg(MSG_DATA, payload))
            flag = ' [超阈值]' if alarm else ''
            print(f'[{self.dev_id}] 上报 温度={temp}℃ 湿度={hum}% 烟雾={smoke}{flag}')

            tick += 1
            if tick % 3 == 0:              # 每3轮发一次心跳
                self.tcp_sock.sendall(pack_msg(MSG_HEARTBEAT, self.dev_bytes))
                print(f'[{self.dev_id}] 发送心跳')

            time.sleep(2)

        if self.tcp_sock:
            self.tcp_sock.close()


if __name__ == '__main__':
    dev = sys.argv[1] if len(sys.argv) > 1 else 'room1'
    ip = sys.argv[2] if len(sys.argv) > 2 else '127.0.0.1'
    print('=' * 56)
    print(f' 模拟节点启动: ID={dev}  网关IP={ip}')
    print('=' * 56)
    SimNode(dev, ip).run()
