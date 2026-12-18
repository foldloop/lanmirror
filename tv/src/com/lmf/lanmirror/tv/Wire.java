package com.lmf.lanmirror.tv;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;

final class Wire {
    static final int HELLO = 1, HELLO_OK = 2, ERROR = 3;
    static final int VIDEO_CONFIG = 0x10, VIDEO_FRAME = 0x11, AUDIO_FRAME = 0x12;
    static final int CONTROL = 0x20, REQUEST_KEYFRAME = 0x22, PING = 0x30, PONG = 0x31;
    private static final int MAX_PAYLOAD = 4 * 1024 * 1024;

    final int type, flags;
    final long timestamp;
    final byte[] payload;

    Wire(DataInputStream input) throws IOException {
        type = input.readUnsignedByte();
        flags = input.readUnsignedByte();
        int reserved = input.readUnsignedShort();
        int length = input.readInt();
        timestamp = input.readLong();
        if (reserved != 0 || length < 0 || length > MAX_PAYLOAD) throw new IOException("无效的帧头");
        payload = new byte[length];
        input.readFully(payload);
    }

    static void send(DataOutputStream output, int type, byte[] payload) throws IOException {
        if (payload.length > MAX_PAYLOAD) throw new IOException("消息过大");
        output.writeByte(type);
        output.writeByte(0);
        output.writeShort(0);
        output.writeInt(payload.length);
        output.writeLong(System.nanoTime() / 1000);
        output.write(payload);
        output.flush();
    }
}
