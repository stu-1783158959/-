#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
智慧寝室 —— 模拟节点【控制演示专用版】
============================================================
用途：汇报演示时，持续上报超阈值数据，让网关不断下发控制指令，
      风扇(继电器)、蜂鸣器一直处于报警状态，效果直观、随时可见。

与 sim_node.py 的唯一区别：
    sim_node.py      每 8 轮才制造一次超阈值（默认正常值）
    sim_node_demo.py 每一轮都是超阈值（温度33.5℃ 烟雾780），持续报警

协议与 protocol.h 完全一致，网关 gateway.c 无需任何改动。

用法（先起网关 ./gateway，再开两个终端）：
    python3 sim_node_demo.py room1 127.0.0.1
    python3 sim_node_demo.py room2 127.0.0.1
    演示结束后 Ctrl+C 停止；想恢复正常模拟改用 sim_node.py。
"""

import socket
import struct
import sys
import time
import threading

# ================= 协议常量（与 protocol.h 一致）=================
MAGIC = 0xA5A5
VERSION = 1
DEV_ID_LEN = 16
HDR_FMT = '<HBBHH'
HDR_SIZE = 8

MSG_DISCOVER     = 1
MSG_DISCOVER_RSP = 2
MSG_REGISTER     = 3
MSG_REGISTER_ACK = 4
MSG_DATA         = 5
MSG_HEARTBEAT    = 6
MSG_CTRL         = 7
MSG_CTRL_ACK     = 8

UDP_PORT = 8888
UDP_ACK_PORT = 8890
TCP_PORT = 8889


def checksum(buf: bytes) -> int:
    return sum(buf) & 0xFFFF


def pack_msg(msg_type: int, payload: bytes = b'') -> bytes:
    header = struct.pack(HDR_FMT, MAGIC, VERSION, msg_type, len(payload), 0)
    packet = header + payload
    cs = checksum(packet)
    return packet[:6] + struct.pack('<H', cs) + packet[8:]


def parse_frames(buf: bytearray):
    frames = []
    while len(buf) >= HDR_SIZE:
        magic, ver, mtype, length, cs = struct.unpack(HDR_FMT, buf[:HDR_SIZE])
        if magic != MAGIC:
            buf.pop(0)
            continue
        frame_len = HDR_SIZE + length
        if len(buf) < frame_len:
            break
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

    def udp_loop(self):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            sock.bind(('0.0.0.0', UDP_PORT))
        except OSError:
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
                    ack_target = (peer[0], UDP_ACK_PORT)
                    sock.sendto(rsp, ack_target)
                    print(f'[{self.dev_id}] 应答UDP发现 -> {ack_target[0]}:{UDP_ACK_PORT}')
        sock.close()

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

    def run(self):
        threading.Thread(target=self.udp_loop, daemon=True).start()
        try:
            self.tcp_sock = socket.create_connection(
                (self.gateway_ip, TCP_PORT), timeout=5)
        except OSError as e:
            print(f'[{self.dev_id}] 连接网关失败: {e}')
            return
        print(f'[{self.dev_id}] 已连接网关 {self.gateway_ip}:{TCP_PORT}')
        threading.Thread(target=self.tcp_recv_loop, daemon=True).start()
        self.tcp_sock.sendall(pack_msg(MSG_REGISTER, self.dev_bytes))
        print(f'[{self.dev_id}] 已发送注册请求')

        tick = 0
        while self.running:
            # 【演示模式】每一轮都上报超阈值，持续触发网关控制
            temp = 33.5          # > 30.0℃ 触发风扇
            hum = 62.0
            smoke = 780          # > 600 触发蜂鸣器
            alarm = 1

            payload = struct.pack(
                '<16shHHB',
                self.dev_bytes,
                int(temp * 10), int(hum * 10), smoke, alarm)
            self.tcp_sock.sendall(pack_msg(MSG_DATA, payload))
            print(f'[{self.dev_id}] 上报 温度={temp}℃ 湿度={hum}% 烟雾={smoke} [超阈值]')

            tick += 1
            if tick % 3 == 0:
                self.tcp_sock.sendall(pack_msg(MSG_HEARTBEAT, self.dev_bytes))
                print(f'[{self.dev_id}] 发送心跳')
            time.sleep(2)

        if self.tcp_sock:
            self.tcp_sock.close()


if __name__ == '__main__':
    dev = sys.argv[1] if len(sys.argv) > 1 else 'room1'
    ip = sys.argv[2] if len(sys.argv) > 2 else '127.0.0.1'
    print('=' * 56)
    print(f' 【控制演示模式】节点={dev}  网关IP={ip}')
    print(' 持续上报超阈值(33.5℃/烟雾780)，网关将不断下发控制指令')
    print('=' * 56)
    SimNode(dev, ip).run()
