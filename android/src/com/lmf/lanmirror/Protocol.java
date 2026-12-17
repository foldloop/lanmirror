package com.lmf.lanmirror;

import org.json.JSONObject;
import java.io.*;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

final class Protocol {
    static final int HELLO=1, HELLO_OK=2, ERROR=3, VIDEO_CONFIG=0x10, VIDEO_FRAME=0x11, AUDIO_FRAME=0x12,
            CONTROL=0x20, SET_PROFILE=0x21, REQUEST_KEYFRAME=0x22, PING=0x30, PONG=0x31;
    static final int MAX_PAYLOAD=4*1024*1024;
    static final class Frame { final int type, flags; final long timestamp; final byte[] payload;
        Frame(int t,int f,long ts,byte[] p){type=t;flags=f;timestamp=ts;payload=p;} }
    static Frame read(InputStream in) throws IOException {
        byte[] h=new byte[16]; readFully(in,h);
        ByteBuffer b=ByteBuffer.wrap(h).order(ByteOrder.BIG_ENDIAN);
        int type=b.get()&255, flags=b.get()&255; b.getShort(); long length=Integer.toUnsignedLong(b.getInt()); long ts=b.getLong();
        if(length>MAX_PAYLOAD) throw new IOException("payload too large");
        byte[] p=new byte[(int)length]; readFully(in,p); return new Frame(type,flags,ts,p);
    }
    static void write(OutputStream out,int type,int flags,long timestamp,byte[] payload) throws IOException {
        write(out,out,type,flags,timestamp,payload);
    }
    static void write(OutputStream out,Object lock,int type,int flags,long timestamp,byte[] payload) throws IOException {
        if(payload==null) payload=new byte[0]; if(payload.length>MAX_PAYLOAD) throw new IOException("payload too large");
        ByteBuffer b=ByteBuffer.allocate(16).order(ByteOrder.BIG_ENDIAN);
        b.put((byte)type).put((byte)flags).putShort((short)0).putInt(payload.length).putLong(timestamp);
        synchronized(lock){out.write(b.array());out.write(payload);out.flush();}
    }
    static byte[] json(JSONObject json){return json.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8);}
    static JSONObject parse(byte[] data) throws Exception {return new JSONObject(new String(data,java.nio.charset.StandardCharsets.UTF_8));}
    static void readFully(InputStream in,byte[] data) throws IOException {int off=0;while(off<data.length){int n=in.read(data,off,data.length-off);if(n<0)throw new EOFException();off+=n;}}
    private Protocol(){}
}
