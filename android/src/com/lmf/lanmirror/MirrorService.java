package com.lmf.lanmirror;

import android.app.*;
import android.content.*;
import android.hardware.display.*;
import android.media.*;
import android.media.projection.*;
import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import android.os.*;
import android.util.DisplayMetrics;
import android.view.*;
import org.json.JSONObject;
import java.io.*;
import java.net.*;
import java.nio.ByteBuffer;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.atomic.AtomicBoolean;

public final class MirrorService extends Service {
    public static final String ACTION_START="com.lmf.lanmirror.START", ACTION_STOP="com.lmf.lanmirror.STOP", ACTION_PROFILE="com.lmf.lanmirror.PROFILE";
    public static volatile boolean running=false;
    public static volatile String pairingCode="------", profile="balanced";
    private static final String TAG="LanMirror", CHANNEL="lanmirror_projection";
    private final Object lifecycle=new Object();
    private final AtomicBoolean stopping=new AtomicBoolean(true);
    private MediaProjection projection; private VirtualDisplay virtualDisplay; private volatile MediaCodec codec; private Surface inputSurface;
    private ServerSocket server; private volatile Socket client; private Thread acceptThread, controlThread, encodeThread;
    private AudioSession audioSession;
    private volatile Object sendLock=new Object();
    private NsdManager nsdManager; private NsdManager.RegistrationListener nsdRegistration;
    private DisplayManager displayManager; private DisplayManager.DisplayListener displayListener;
    private volatile OutputStream output; private volatile boolean configPending=true,waitingForKeyFrame=true;
    private volatile byte[] cachedConfig;
    private volatile int encoderGeneration, activeEncoderGeneration=-1;
    private int width,height,rotation; private int targetLong=1280,fps=30,bitrate=4_000_000;
    private final SecureRandom random=new SecureRandom(); private int badPairingAttempts,badTokenAttempts;
    private static final class AudioPacket { final byte[] data; final long timestamp; AudioPacket(byte[] d,long t){data=d;timestamp=t;} }

    @Override public void onCreate(){super.onCreate();profile=getSharedPreferences("settings",MODE_PRIVATE).getString("profile","balanced");createChannel();}
    @Override public int onStartCommand(Intent intent,int flags,int startId){if(intent==null)return START_NOT_STICKY;String action=intent.getAction();
        if(ACTION_STOP.equals(action)){stopSession();stopSelf();}
        else if(ACTION_PROFILE.equals(action)){setProfile(intent.getStringExtra("profile"));}
        else if(ACTION_START.equals(action)){int result=intent.getIntExtra("resultCode",0);Intent data=intent.getParcelableExtra("resultData");setProfile(intent.getStringExtra("profile"));if(data!=null)startSession(result,data);}
        return START_NOT_STICKY;
    }
    private void startSession(int result,Intent data){synchronized(lifecycle){if(!stopping.get())stopSessionLocked();stopping.set(false);running=true;pairingCode=String.format(java.util.Locale.US,"%06d",random.nextInt(1_000_000));
        badPairingAttempts=badTokenAttempts=0;
        try{boolean recordPermission=checkSelfPermission(android.Manifest.permission.RECORD_AUDIO)==android.content.pm.PackageManager.PERMISSION_GRANTED;int serviceTypes=android.content.pm.ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION;if(Build.VERSION.SDK_INT>=30&&recordPermission)serviceTypes|=android.content.pm.ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE;if(Build.VERSION.SDK_INT>=29)startForeground(1,notification(),serviceTypes);else startForeground(1,notification());MediaProjectionManager m=(MediaProjectionManager)getSystemService(MEDIA_PROJECTION_SERVICE);projection=m.getMediaProjection(result,data);if(projection==null)throw new IOException("MediaProjection unavailable");projection.registerCallback(new MediaProjection.Callback(){@Override public void onStop(){stopSession();stopSelf();}},new Handler(Looper.getMainLooper()));updateDimensions();configureCodec();startServer();startNsd();watchRotation();android.util.Log.d(TAG,"Projection started code="+pairingCode);}
        catch(Exception e){android.util.Log.d(TAG,"Could not start projection",e);stopSessionLocked();stopSelf();}
    }}
    private void setProfile(String p){if(!"eco".equals(p)&&!"balanced".equals(p)&&!"smooth".equals(p))p="balanced";profile=p;getSharedPreferences("settings",MODE_PRIVATE).edit().putString("profile",p).apply();applyProfile();if(running){synchronized(lifecycle){try{rebuildEncoder();}catch(Exception e){android.util.Log.d(TAG,"Profile rebuild failed",e);stopSession();}}}}
    private void applyProfile(){switch(profile){case "eco":targetLong=960;fps=30;bitrate=2_500_000;break;case "smooth":targetLong=1920;fps=60;bitrate=10_000_000;break;default:targetLong=1280;fps=30;bitrate=4_000_000;}}
    private void updateDimensions(){Display d=((android.view.WindowManager)getSystemService(WINDOW_SERVICE)).getDefaultDisplay();DisplayMetrics dm=new DisplayMetrics();d.getRealMetrics(dm);width=dm.widthPixels;height=dm.heightPixels;rotation=d.getRotation();}
    private int[] encodeDimensions(){int longEdge=Math.max(width,height),shortEdge=Math.min(width,height);int eLong=Math.min(longEdge,Math.max(16,(targetLong/16)*16));eLong=(eLong/16)*16;int eShort=Math.max(2,((int)(shortEdge*(eLong/(double)longEdge)))/2)*2;return width>=height?new int[]{eLong,eShort}:new int[]{eShort,eLong};}
    private void configureCodec()throws IOException{int[] size=encodeDimensions();MediaCodecInfo info=selectEncoder(size);if(info==null)throw new IOException("No AVC encoder supports requested size");MediaCodecInfo.VideoCapabilities vc=info.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_AVC).getVideoCapabilities();if(!vc.isSizeSupported(size[0],size[1]))throw new IOException("Unsupported AVC size");MediaFormat f=MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC,size[0],size[1]);f.setInteger(MediaFormat.KEY_COLOR_FORMAT,MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);f.setInteger(MediaFormat.KEY_BIT_RATE,bitrate);f.setInteger(MediaFormat.KEY_FRAME_RATE,fps);f.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL,2);f.setInteger(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER,100000);f.setInteger(MediaFormat.KEY_BITRATE_MODE,MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR);if(Build.VERSION.SDK_INT>=29)f.setInteger(MediaFormat.KEY_MAX_B_FRAMES,0);if(Build.VERSION.SDK_INT>=30)f.setInteger(MediaFormat.KEY_LOW_LATENCY,1);f.setInteger(MediaFormat.KEY_PRIORITY,0);
        codec=MediaCodec.createByCodecName(info.getName());codec.configure(f,null,null,MediaCodec.CONFIGURE_FLAG_ENCODE);inputSurface=codec.createInputSurface();codec.start();int dpi=getResources().getDisplayMetrics().densityDpi;if(virtualDisplay==null){virtualDisplay=projection.createVirtualDisplay("LanMirror",size[0],size[1],dpi,DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,inputSurface,null,new Handler(Looper.getMainLooper()));if(virtualDisplay==null)throw new IOException("VirtualDisplay unavailable");}else{virtualDisplay.resize(size[0],size[1],dpi);virtualDisplay.setSurface(inputSurface);}configPending=true;}
    private MediaCodecInfo selectEncoder(int[] size){MediaCodecList list=new MediaCodecList(MediaCodecList.REGULAR_CODECS);MediaCodecInfo fallback=null;int fallbackWidth=0,fallbackHeight=0;for(MediaCodecInfo candidate:list.getCodecInfos())if(candidate.isEncoder())for(String type:candidate.getSupportedTypes())if(MediaFormat.MIMETYPE_VIDEO_AVC.equalsIgnoreCase(type)){MediaCodecInfo.VideoCapabilities vc=candidate.getCapabilitiesForType(type).getVideoCapabilities();if(vc.isSizeSupported(size[0],size[1]))return candidate;if(fallback==null){int w=(size[0]/16)*16,h=(size[1]/16)*16;for(;w>=16&&h>=16;w-=16,h-=16)if(vc.isSizeSupported(w,h)){fallback=candidate;fallbackWidth=w;fallbackHeight=h;break;}}}if(fallback!=null){size[0]=fallbackWidth;size[1]=fallbackHeight;}return fallback;}
    private void rebuildEncoder()throws IOException{encoderGeneration++;cachedConfig=null;if(virtualDisplay!=null)virtualDisplay.setSurface(null);releaseCodec();updateDimensions();configureCodec();if(client!=null&&client.isConnected()){requestKeyFrame();startEncoderThread();}}
    private void releaseCodec(){Thread old=encodeThread;if(old!=null&&old!=Thread.currentThread())try{old.join(200);}catch(InterruptedException e){Thread.currentThread().interrupt();}MediaCodec oldCodec=codec;if(oldCodec!=null){try{oldCodec.stop();}catch(Exception ignored){}try{oldCodec.release();}catch(Exception ignored){}codec=null;}if(inputSurface!=null){inputSurface.release();inputSurface=null;}}
    private void releaseEncoder(){if(virtualDisplay!=null){virtualDisplay.release();virtualDisplay=null;}releaseCodec();}
    private void startServer()throws IOException{
        ServerSocket listener=new ServerSocket();
        server=listener;
        listener.setReuseAddress(true);
        listener.bind(new InetSocketAddress(27183));
        listener.setReceiveBufferSize(32768);
        acceptThread=new Thread(()->acceptLoop(listener),"LanMirror-Accept");
        acceptThread.start();
    }
    private void startNsd(){
        nsdManager=(NsdManager)getSystemService(NSD_SERVICE);
        NsdServiceInfo info=new NsdServiceInfo();
        info.setServiceName(Build.MODEL);
        info.setServiceType("_lanmirror._tcp.");
        info.setPort(27183);
        if(Build.VERSION.SDK_INT>=30){
            try{info.setAttribute("name",Build.MODEL);}
            catch(Throwable error){android.util.Log.d(TAG,"NSD name attribute unavailable",error);}
        }
        nsdRegistration=new NsdManager.RegistrationListener(){public void onRegistrationFailed(NsdServiceInfo service,int error){android.util.Log.d(TAG,"NSD registration failed: "+error);}public void onUnregistrationFailed(NsdServiceInfo service,int error){android.util.Log.d(TAG,"NSD unregister failed: "+error);}public void onServiceRegistered(NsdServiceInfo service){}public void onServiceUnregistered(NsdServiceInfo service){}};
        try{nsdManager.registerService(info,NsdManager.PROTOCOL_DNS_SD,nsdRegistration);}catch(Exception e){android.util.Log.d(TAG,"NSD unavailable",e);nsdRegistration=null;}
    }
    private void stopNsd(){if(nsdManager!=null&&nsdRegistration!=null)try{nsdManager.unregisterService(nsdRegistration);}catch(Exception ignored){}nsdRegistration=null;nsdManager=null;}
    private void acceptLoop(ServerSocket listener){
        while(!listener.isClosed()){
            Socket socket=null;
            try{
                socket=listener.accept();
                socket.setTcpNoDelay(true);
                socket.setKeepAlive(true);
                socket.setSoTimeout(10000);
                socket.setReceiveBufferSize(32768);
                socket.setSendBufferSize(32768);
                synchronized(lifecycle){
                    if(stopping.get()||server!=listener){socket.close();return;}
                    if(client!=null){sendError(socket,"busy");socket.close();continue;}
                    client=socket;
                }
                if(!handshake(socket))closeClient(socket);
            }catch(Exception error){
                if(!listener.isClosed())android.util.Log.d(TAG,"Accept or handshake failed",error);
                if(socket!=null){
                    closeClient(socket);
                    try{socket.close();}catch(IOException ignored){}
                }
            }
        }
    }
    private long failureDelay(boolean tokenAttempt){
        int failures=tokenAttempt?++badTokenAttempts:++badPairingAttempts;
        if(!tokenAttempt&&failures%5==0){
            pairingCode=String.format(java.util.Locale.US,"%06d",random.nextInt(1_000_000));
            uiUpdate();
        }
        return 250L<<Math.min(failures-1,4);
    }
    private boolean handshake(Socket socket)throws Exception{
        Protocol.Frame frame=Protocol.read(socket.getInputStream());
        if(frame.type!=Protocol.HELLO)throw new IOException("HELLO required");
        JSONObject hello=Protocol.parse(frame.payload);
        if(hello.optInt("version",0)!=1)throw new IOException("protocol version mismatch");
        String suppliedToken=hello.optString("token","");
        boolean tokenAttempt=!suppliedToken.isEmpty()||(hello.has("token")&&!hello.has("code"));
        String supplied=tokenAttempt?suppliedToken:hello.optString("code","");
        OutputStream stream=socket.getOutputStream();
        Object lock=new Object();
        JSONObject ok=new JSONObject();
        long delay=0;
        synchronized(lifecycle){
            if(client!=socket||stopping.get())return false;
            SharedPreferences prefs=getSharedPreferences("settings",MODE_PRIVATE);
            String savedToken=prefs.getString("pairing_token","");
            String expected=tokenAttempt?savedToken:pairingCode;
            if(expected.isEmpty()||!MessageDigest.isEqual(expected.getBytes(java.nio.charset.StandardCharsets.UTF_8),supplied.getBytes(java.nio.charset.StandardCharsets.UTF_8))){
                delay=failureDelay(tokenAttempt);
            }else{
                badTokenAttempts=0;
                if(!tokenAttempt){
                    badPairingAttempts=0;
                    savedToken=createPairingToken();
                    prefs.edit().putString("pairing_token",savedToken).apply();
                }
                ok.put("device",Build.MODEL);
                ok.put("width",width);
                ok.put("height",height);
                ok.put("codec","h264");
                ok.put("profile",profile);
                ok.put("audio",prepareAudioCapture());
                ok.put("token",savedToken);
            }
        }
        if(delay>0){
            Thread.sleep(delay);
            sendError(socket,tokenAttempt?"配对令牌无效":"配对码错误");
            return false;
        }
        Protocol.write(stream,lock,Protocol.HELLO_OK,0,System.nanoTime()/1000,Protocol.json(ok));
        byte[] config=cachedConfig;
        if(config!=null)Protocol.write(stream,lock,Protocol.VIDEO_CONFIG,0,System.nanoTime()/1000,config);
        socket.setSoTimeout(5000);
        synchronized(lifecycle){
            if(client!=socket||stopping.get())return false;
            sendLock=lock;
            output=stream;
            encoderGeneration++;
            configPending=true;
            waitingForKeyFrame=true;
            startAudioCapture(stream,lock);
            controlThread=new Thread(()->controlLoop(socket),"LanMirror-Control");
            controlThread.start();
            requestKeyFrame();
            startEncoderThread();
            return true;
        }
    }
    private String createPairingToken(){byte[] bytes=new byte[24];random.nextBytes(bytes);StringBuilder value=new StringBuilder(48);for(byte b:bytes)value.append(String.format(java.util.Locale.US,"%02x",b&255));return value.toString();}
    private static final class AudioSession {
        final AudioRecord record;
        final ArrayBlockingQueue<AudioPacket> queue=new ArrayBlockingQueue<>(10);
        volatile boolean running=true;
        Thread capture,sender;
        boolean captureFinished,releasePending;

        AudioSession(AudioRecord record){this.record=record;}

        synchronized void captureEnded(){
            running=false;
            captureFinished=true;
            if(releasePending)releaseRecord();
        }
        synchronized void releaseWhenIdle(){
            if(capture==null||capture.getState()==Thread.State.NEW||captureFinished)releaseRecord();
            else releasePending=true;
        }
        private void releaseRecord(){
            try{record.release();}catch(Exception error){android.util.Log.d(TAG,"Audio release failed",error);}
        }
    }
    private boolean prepareAudioCapture(){
        releaseAudioCapture();
        if(Build.VERSION.SDK_INT<29||checkSelfPermission(android.Manifest.permission.RECORD_AUDIO)!=android.content.pm.PackageManager.PERMISSION_GRANTED||projection==null)return false;
        try{
            AudioPlaybackCaptureConfiguration config=new AudioPlaybackCaptureConfiguration.Builder(projection).addMatchingUsage(AudioAttributes.USAGE_MEDIA).addMatchingUsage(AudioAttributes.USAGE_GAME).addMatchingUsage(AudioAttributes.USAGE_UNKNOWN).build();
            AudioFormat format=new AudioFormat.Builder().setEncoding(AudioFormat.ENCODING_PCM_16BIT).setSampleRate(48000).setChannelMask(AudioFormat.CHANNEL_IN_STEREO).build();
            int min=AudioRecord.getMinBufferSize(48000,AudioFormat.CHANNEL_IN_STEREO,AudioFormat.ENCODING_PCM_16BIT);
            if(min<=0)return false;
            AudioRecord record=new AudioRecord.Builder().setAudioFormat(format).setBufferSizeInBytes(Math.max(min,7680)).setAudioPlaybackCaptureConfig(config).build();
            audioSession=new AudioSession(record);
            if(record.getState()!=AudioRecord.STATE_INITIALIZED){releaseAudioCapture();return false;}
            record.startRecording();
            if(record.getRecordingState()!=AudioRecord.RECORDSTATE_RECORDING){releaseAudioCapture();return false;}
            return true;
        }catch(Exception error){
            android.util.Log.d(TAG,"Audio playback capture unavailable",error);
            releaseAudioCapture();
            return false;
        }
    }
    private void startAudioCapture(OutputStream stream,Object lock){
        AudioSession session=audioSession;
        if(session==null)return;
        session.sender=new Thread(()->audioSendLoop(session,stream,lock),"LanMirror-AudioSend");
        session.capture=new Thread(()->audioCaptureLoop(session),"LanMirror-AudioCapture");
        session.sender.start();
        session.capture.start();
    }
    private void audioCaptureLoop(AudioSession session){
        AudioRecord record=session.record;
        try{
            while(session.running){
                byte[] packet=new byte[1920];
                int offset=0;
                long timestamp=System.nanoTime()/1000;
                while(offset<packet.length&&session.running){
                    int count=record.read(packet,offset,packet.length-offset,AudioRecord.READ_BLOCKING);
                    if(count<=0)return;
                    offset+=count;
                }
                if(!session.running)return;
                AudioPacket next=new AudioPacket(packet,timestamp);
                if(!session.queue.offer(next)){
                    session.queue.poll();
                    session.queue.offer(next);
                }
            }
        }catch(Exception error){
            if(session.running)android.util.Log.d(TAG,"Audio capture stopped",error);
        }finally{session.captureEnded();}
    }
    private void audioSendLoop(AudioSession session,OutputStream stream,Object lock){
        try{
            while(session.running){
                AudioPacket packet=session.queue.poll(100,java.util.concurrent.TimeUnit.MILLISECONDS);
                if(packet!=null&&session.running)Protocol.write(stream,lock,Protocol.AUDIO_FRAME,0,packet.timestamp,packet.data);
            }
        }catch(InterruptedException interrupted){
            Thread.currentThread().interrupt();
        }catch(Exception error){
            if(session.running)android.util.Log.d(TAG,"Audio sender stopped",error);
        }finally{session.running=false;}
    }
    private void releaseAudioCapture(){
        AudioSession session=audioSession;
        if(session==null)return;
        session.running=false;
        try{session.record.stop();}catch(Exception ignored){}
        if(session.sender!=null)session.sender.interrupt();
        try{
            if(session.capture!=null)session.capture.join(300);
            if(session.sender!=null)session.sender.join(300);
        }catch(InterruptedException interrupted){Thread.currentThread().interrupt();}
        session.releaseWhenIdle();
        audioSession=null;
    }
    private void uiUpdate(){new Handler(Looper.getMainLooper()).post(()->{if(running){((NotificationManager)getSystemService(NOTIFICATION_SERVICE)).notify(1,notification());MainActivity.refreshVisible();}});}
    private void sendError(Socket socket,String message){
        try{
            JSONObject error=new JSONObject().put("message",message);
            Protocol.write(socket.getOutputStream(),Protocol.ERROR,0,System.nanoTime()/1000,Protocol.json(error));
        }catch(Exception ignored){}
    }
    private void controlLoop(Socket s){try{InputStream in=s.getInputStream();while(!stopping.get()&&s==client){Protocol.Frame f=Protocol.read(in);switch(f.type){case Protocol.CONTROL:MirrorAccessibilityService.dispatch(Protocol.parse(f.payload));break;case Protocol.SET_PROFILE:setProfile(Protocol.parse(f.payload).optString("profile"));break;case Protocol.REQUEST_KEYFRAME:requestKeyFrame();break;case Protocol.PING:if(f.payload.length!=8)throw new IOException("invalid ping");Protocol.write(s.getOutputStream(),sendLock,Protocol.PONG,0,System.nanoTime()/1000,f.payload);break;default:throw new IOException("unexpected message");}}}catch(Exception e){if(!stopping.get())android.util.Log.d(TAG,"Control connection ended",e);}finally{closeClient(s);}}
    private void startEncoderThread(){int generation=encoderGeneration;OutputStream sessionOutput=output;Socket session=client;if(sessionOutput==null||session==null)return;if(encodeThread!=null&&encodeThread.isAlive()&&activeEncoderGeneration==generation)return;activeEncoderGeneration=generation;encodeThread=new Thread(()->encodeLoop(generation,sessionOutput,session),"LanMirror-Encoder");encodeThread.start();}
    private void encodeLoop(int generation,OutputStream sessionOutput,Socket session){MediaCodec.BufferInfo info=new MediaCodec.BufferInfo();while(!stopping.get()&&generation==encoderGeneration){MediaCodec current=codec;if(current==null)break;try{int index=current.dequeueOutputBuffer(info,10000);if(index==MediaCodec.INFO_OUTPUT_FORMAT_CHANGED){sendConfig(current.getOutputFormat(),sessionOutput);continue;}if(index<0)continue;ByteBuffer b=current.getOutputBuffer(index);if(b!=null&&info.size>0){b.position(info.offset);b.limit(info.offset+info.size);byte[] bytes=new byte[info.size];b.get(bytes);if(generation==encoderGeneration){if((info.flags&MediaCodec.BUFFER_FLAG_CODEC_CONFIG)!=0){if(containsParameterSets(bytes)){sendVideoConfig(sessionOutput,bytes);configPending=false;waitingForKeyFrame=true;}}else{boolean key=(info.flags&MediaCodec.BUFFER_FLAG_KEY_FRAME)!=0;if(configPending){sendConfig(current.getOutputFormat(),sessionOutput);configPending=false;}if(!waitingForKeyFrame||key){Protocol.write(sessionOutput,sendLock,Protocol.VIDEO_FRAME,key?1:0,info.presentationTimeUs,bytes);if(key)waitingForKeyFrame=false;}}}}current.releaseOutputBuffer(index,false);}catch(Exception e){if(!stopping.get()&&generation==encoderGeneration){android.util.Log.d(TAG,"Encoder output stopped",e);closeClient(session);}break;}}}
    private void sendConfig(MediaFormat format,OutputStream sessionOutput)throws IOException{ByteArrayOutputStream joined=new ByteArrayOutputStream();for(String key:new String[]{"csd-0","csd-1"})if(format.containsKey(key)){ByteBuffer csd=format.getByteBuffer(key);if(csd!=null){ByteBuffer copy=csd.duplicate();byte[] data=new byte[copy.remaining()];copy.get(data);joined.write(data);}}if(joined.size()>0)sendVideoConfig(sessionOutput,joined.toByteArray());}
    private void sendVideoConfig(OutputStream sessionOutput,byte[] data)throws IOException{Protocol.write(sessionOutput,sendLock,Protocol.VIDEO_CONFIG,0,System.nanoTime()/1000,data);cachedConfig=data.clone();configPending=false;waitingForKeyFrame=true;}
    private boolean containsParameterSets(byte[] data){for(int i=0;i+4<data.length;i++)if(data[i]==0&&data[i+1]==0&&(data[i+2]==1||data[i+2]==0&&data[i+3]==1)){int n=data[i+2]==1?i+3:i+4;if(n<data.length){int type=data[n]&31;if(type==7||type==8)return true;}}return false;}
    private void requestKeyFrame(){MediaCodec c=codec;if(c!=null&&Build.VERSION.SDK_INT>=19)try{Bundle b=new Bundle();b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME,0);c.setParameters(b);}catch(Exception e){android.util.Log.d(TAG,"Keyframe request failed",e);}}
    private void watchRotation(){displayManager=(DisplayManager)getSystemService(DISPLAY_SERVICE);displayListener=new DisplayManager.DisplayListener(){public void onDisplayAdded(int id){}public void onDisplayRemoved(int id){}public void onDisplayChanged(int id){if(id==Display.DEFAULT_DISPLAY&&!stopping.get()){Display d=displayManager.getDisplay(id);if(d!=null&&d.getRotation()!=rotation){synchronized(lifecycle){try{rebuildEncoder();}catch(Exception e){android.util.Log.d(TAG,"Rotation rebuild failed",e);stopSession();}}}}}};displayManager.registerDisplayListener(displayListener,new Handler(Looper.getMainLooper()));}
    private void closeClient(Socket socket){
        synchronized(lifecycle){
            if(client!=socket)return;
            client=null;
            output=null;
            encoderGeneration++;
            try{socket.close();}catch(IOException ignored){}
            releaseAudioCapture();
            MirrorAccessibilityService.endAllStrokes();
        }
    }
    private void stopSession(){synchronized(lifecycle){stopSessionLocked();}}
    private void stopSessionLocked(){
        if(stopping.getAndSet(true))return;
        running=false;
        pairingCode="------";
        stopNsd();
        if(server!=null){try{server.close();}catch(IOException ignored){}server=null;}
        if(client!=null)closeClient(client);
        if(displayManager!=null&&displayListener!=null){
            try{displayManager.unregisterDisplayListener(displayListener);}catch(Exception ignored){}
            displayListener=null;
            displayManager=null;
        }
        releaseEncoder();
        if(projection!=null){try{projection.stop();}catch(Exception ignored){}projection=null;}
        stopForeground(STOP_FOREGROUND_REMOVE);
        android.util.Log.d(TAG,"Projection stopped");
    }
    private Notification notification(){Intent stop=new Intent(this,MirrorService.class).setAction(ACTION_STOP);PendingIntent pi=PendingIntent.getService(this,1,stop,PendingIntent.FLAG_UPDATE_CURRENT|PendingIntent.FLAG_IMMUTABLE);return new Notification.Builder(this,CHANNEL).setContentTitle("LanMirror").setContentText("正在投屏 · 点击停止").setSmallIcon(android.R.drawable.presence_video_online).setOngoing(true).addAction(new Notification.Action.Builder(null,"停止",pi).build()).build();}
    private void createChannel(){if(Build.VERSION.SDK_INT>=26){NotificationChannel c=new NotificationChannel(CHANNEL,"LanMirror 投屏",NotificationManager.IMPORTANCE_LOW);((NotificationManager)getSystemService(NOTIFICATION_SERVICE)).createNotificationChannel(c);}}
    @Override public void onDestroy(){stopSession();super.onDestroy();}
    @Override public IBinder onBind(Intent intent){return null;}
}
