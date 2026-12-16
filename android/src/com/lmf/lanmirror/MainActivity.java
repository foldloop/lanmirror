package com.lmf.lanmirror;

import android.Manifest;
import android.app.*;
import android.content.*;
import android.content.pm.PackageManager;
import android.media.projection.MediaProjectionConfig;
import android.media.projection.MediaProjectionManager;
import android.graphics.Color;
import android.os.*;
import android.provider.Settings;
import android.view.Gravity;
import android.widget.*;
import java.net.*;
import java.util.Enumeration;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

public final class MainActivity extends Activity {
    private static volatile MainActivity visible;
    private TextView status, ip, code, accessibility;
    private Button toggle;
    private RadioGroup profiles;
    private boolean waitingProjection;
    private final android.os.Handler uiHandler=new android.os.Handler(android.os.Looper.getMainLooper());
    private final Runnable refreshTask=new Runnable(){@Override public void run(){refresh();if(!isFinishing())uiHandler.postDelayed(this,700);}};
    private static final int CAPTURE_REQUEST=41, NOTIFICATION_REQUEST=42;

    @Override public void onCreate(Bundle state){super.onCreate(state);visible=this;getWindow().setStatusBarColor(Color.rgb(17,21,29));getWindow().setNavigationBarColor(Color.rgb(17,21,29));buildUi();refresh();
        if(Build.VERSION.SDK_INT>=33&&checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS)!=PackageManager.PERMISSION_GRANTED)requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS},NOTIFICATION_REQUEST);
    }
    private void buildUi(){
        ScrollView scroll=new ScrollView(this);scroll.setFillViewport(true);LinearLayout root=new LinearLayout(this);root.setOrientation(LinearLayout.VERTICAL);root.setGravity(Gravity.CENTER_HORIZONTAL);root.setPadding(dp(24),dp(24),dp(24),dp(24));root.setBackgroundColor(Color.rgb(17,21,29));scroll.addView(root);setContentView(scroll);
        TextView title=text("LanMirror 局域投屏",26,true);root.addView(title,matchWrap());
        status=text("状态：未启动",18,true);status.setPadding(0,dp(26),0,dp(8));root.addView(status,matchWrap());
        ip=text("手机 IP：获取中…",18,false);root.addView(ip,matchWrap());
        TextView codeLabel=text("配对码",16,false);codeLabel.setPadding(0,dp(22),0,0);root.addView(codeLabel,matchWrap());
        code=text("------",44,true);root.addView(code,matchWrap());
        Button access=new Button(this);access.setText("开启无障碍");root.addView(access,matchWrap());access.setOnClickListener(v->startActivity(new Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)));
        accessibility=text("无障碍服务：未开启",16,false);accessibility.setPadding(0,dp(4),0,dp(12));root.addView(accessibility,matchWrap());
        TextView quality=text("画质档位",18,true);quality.setPadding(0,dp(12),0,dp(6));root.addView(quality,matchWrap());
        profiles=new RadioGroup(this);profiles.setOrientation(RadioGroup.VERTICAL);String[] labels={"eco（省流量）","balanced（均衡，默认）","smooth（高帧率）"};String[] ids={"eco","balanced","smooth"};String selected=getSharedPreferences("settings",MODE_PRIVATE).getString("profile","balanced");
        for(int i=0;i<3;i++){RadioButton r=new RadioButton(this);r.setId(100+i);r.setText(labels[i]);r.setTextColor(Color.WHITE);profiles.addView(r);if(ids[i].equals(selected))r.setChecked(true);}
        root.addView(profiles,matchWrap());profiles.setOnCheckedChangeListener((g,id)->{String p=id==100?"eco":id==102?"smooth":"balanced";getSharedPreferences("settings",MODE_PRIVATE).edit().putString("profile",p).apply();MirrorService.profile=p;if(MirrorService.running)startService(new Intent(this,MirrorService.class).setAction(MirrorService.ACTION_PROFILE).putExtra("profile",p));});
        toggle=new Button(this);toggle.setText("开始投屏");LinearLayout.LayoutParams bp=matchWrap();bp.topMargin=dp(20);root.addView(toggle,bp);toggle.setOnClickListener(v->toggleProjection());
        TextView help=text("电脑连接本机 IP:27183，并输入配对码。请让手机与电脑处于同一局域网。",15,false);help.setPadding(0,dp(18),0,0);root.addView(help,matchWrap());
    }
    private void toggleProjection(){if(MirrorService.running){startService(new Intent(this,MirrorService.class).setAction(MirrorService.ACTION_STOP));refresh();return;}waitingProjection=true;MediaProjectionManager manager=(MediaProjectionManager)getSystemService(MEDIA_PROJECTION_SERVICE);Intent capture=Build.VERSION.SDK_INT>=34?manager.createScreenCaptureIntent(MediaProjectionConfig.createConfigForDefaultDisplay()):manager.createScreenCaptureIntent();startActivityForResult(capture,CAPTURE_REQUEST);}
    @Override protected void onActivityResult(int request,int result,Intent data){super.onActivityResult(request,result,data);if(request==CAPTURE_REQUEST){waitingProjection=false;if(result==RESULT_OK&&data!=null){Intent service=new Intent(this,MirrorService.class).setAction(MirrorService.ACTION_START).putExtra("resultCode",result).putExtra("resultData",data).putExtra("profile",getPreferences(0).getString("profile","balanced"));if(Build.VERSION.SDK_INT>=26)startForegroundService(service);else startService(service);}refresh();}}
    @Override protected void onResume(){super.onResume();uiHandler.removeCallbacks(refreshTask);uiHandler.post(refreshTask);}
    @Override protected void onPause(){uiHandler.removeCallbacks(refreshTask);super.onPause();}
    static void refreshVisible(){MainActivity activity=visible;if(activity!=null)activity.runOnUiThread(activity::refresh);}
    @Override protected void onDestroy(){if(visible==this)visible=null;super.onDestroy();}
    private void refresh(){if(status==null)return;boolean active=MirrorService.running;status.setText(active?"状态：正在投屏":"状态："+(waitingProjection?"等待系统授权":"未启动"));ip.setText("手机 IP："+localIp());code.setText(active?MirrorService.pairingCode:"------");toggle.setText(active?"停止投屏":"开始投屏");boolean enabled=MirrorAccessibilityService.instance!=null;accessibility.setText("无障碍服务："+(enabled?"已开启":"未开启"));}
    private String localIp(){try{Enumeration<NetworkInterface> interfaces=NetworkInterface.getNetworkInterfaces();List<NetworkInterface> ordered=Collections.list(interfaces);Collections.sort(ordered,(a,b)->Boolean.compare(!a.getName().startsWith("wlan"),!b.getName().startsWith("wlan")));for(NetworkInterface n:ordered){Enumeration<InetAddress> addresses=n.getInetAddresses();while(addresses.hasMoreElements()){InetAddress a=addresses.nextElement();if(!a.isLoopbackAddress()&&a instanceof Inet4Address)return a.getHostAddress();}}}catch(Exception e){android.util.Log.d("LanMirror","IP lookup failed",e);}return "不可用";}
    private TextView text(String s,int size,boolean bold){TextView t=new TextView(this);t.setText(s);t.setTextColor(Color.WHITE);t.setTextSize(size);if(bold)t.setTypeface(null,1);return t;}
    private LinearLayout.LayoutParams matchWrap(){return new LinearLayout.LayoutParams(-1,-2);}
    private int dp(int v){return (int)(v*getResources().getDisplayMetrics().density+.5f);}
}
