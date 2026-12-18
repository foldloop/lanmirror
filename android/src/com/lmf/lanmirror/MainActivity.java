package com.lmf.lanmirror;

import android.Manifest;
import android.app.*;
import android.content.*;
import android.content.pm.PackageManager;
import android.media.projection.MediaProjectionConfig;
import android.media.projection.MediaProjectionManager;
import android.graphics.Color;
import android.net.Uri;
import android.os.*;
import android.provider.Settings;
import android.view.Gravity;
import android.view.View;
import android.widget.*;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.net.*;
import java.nio.charset.StandardCharsets;
import java.util.Enumeration;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import org.json.JSONObject;

public final class MainActivity extends Activity {
    private static volatile MainActivity visible;
    private TextView status, ip, code, accessibility, update;
    private Button toggle, access;
    private TextView accessHelp;
    private RadioGroup profiles;
    private boolean waitingProjection;
    private final android.os.Handler uiHandler=new android.os.Handler(android.os.Looper.getMainLooper());
    private final Runnable refreshTask=new Runnable(){@Override public void run(){refresh();if(!isFinishing())uiHandler.postDelayed(this,700);}};
    private static final int CAPTURE_REQUEST=41, NOTIFICATION_REQUEST=42, AUDIO_REQUEST=43;

    @Override public void onCreate(Bundle state){super.onCreate(state);visible=this;getWindow().setStatusBarColor(Color.rgb(17,21,29));getWindow().setNavigationBarColor(Color.rgb(17,21,29));buildUi();refresh();
        new Thread(this::checkForUpdate,"release-check").start();
        if(Build.VERSION.SDK_INT>=33&&checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS)!=PackageManager.PERMISSION_GRANTED)requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS},NOTIFICATION_REQUEST);
    }
    private void buildUi(){
        ScrollView scroll=new ScrollView(this);scroll.setFillViewport(true);LinearLayout root=new LinearLayout(this);root.setOrientation(LinearLayout.VERTICAL);root.setGravity(Gravity.CENTER_HORIZONTAL);root.setPadding(dp(24),dp(24),dp(24),dp(24));root.setBackgroundColor(Color.rgb(17,21,29));scroll.addView(root);setContentView(scroll);
        TextView title=text("LanMirror 局域投屏",26,true);root.addView(title,matchWrap());
        status=text("状态：未启动",18,true);status.setPadding(0,dp(26),0,dp(8));root.addView(status,matchWrap());
        update=text("",16,false);update.setTextColor(Color.rgb(120,195,255));update.setVisibility(View.GONE);root.addView(update,matchWrap());
        ip=text("手机 IP：获取中…",18,false);root.addView(ip,matchWrap());
        TextView codeLabel=text("配对码",16,false);codeLabel.setPadding(0,dp(22),0,0);root.addView(codeLabel,matchWrap());
        code=text("------",44,true);root.addView(code,matchWrap());
        accessibility=text("无障碍服务：未开启",16,false);accessibility.setPadding(0,dp(4),0,dp(12));root.addView(accessibility,matchWrap());
        access=new Button(this);access.setText("前往无障碍设置");root.addView(access,matchWrap());
        access.setOnClickListener(view->{
            try{startActivity(new Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS));}
            catch(ActivityNotFoundException | SecurityException failure){
                Toast.makeText(this,"请手动打开系统设置 → 无障碍 → LanMirror 局域投屏",Toast.LENGTH_LONG).show();
            }
        });
        accessHelp=text("仅电脑反控需要开启「LanMirror 局域投屏」。小米/红米若无法开启或开关自动关闭，请在应用信息中选择「允许受限设置」（如有），并允许自启动，然后重试。",15,false);
        root.addView(accessHelp,matchWrap());
        TextView quality=text("画质档位",18,true);quality.setPadding(0,dp(12),0,dp(6));root.addView(quality,matchWrap());
        profiles=new RadioGroup(this);profiles.setOrientation(RadioGroup.VERTICAL);String[] labels={"eco（省流量）","balanced（均衡，默认）","smooth（高帧率）"};String[] ids={"eco","balanced","smooth"};String selected=getSharedPreferences("settings",MODE_PRIVATE).getString("profile","balanced");
        for(int i=0;i<3;i++){RadioButton r=new RadioButton(this);r.setId(100+i);r.setText(labels[i]);r.setTextColor(Color.WHITE);profiles.addView(r);if(ids[i].equals(selected))r.setChecked(true);}
        root.addView(profiles,matchWrap());profiles.setOnCheckedChangeListener((g,id)->{String p=id==100?"eco":id==102?"smooth":"balanced";getSharedPreferences("settings",MODE_PRIVATE).edit().putString("profile",p).apply();MirrorService.profile=p;if(MirrorService.running)startService(new Intent(this,MirrorService.class).setAction(MirrorService.ACTION_PROFILE).putExtra("profile",p));});
        toggle=new Button(this);toggle.setText("开始投屏");LinearLayout.LayoutParams bp=matchWrap();bp.topMargin=dp(20);root.addView(toggle,bp);toggle.setOnClickListener(v->toggleProjection());
        Button resetPairing=new Button(this);resetPairing.setText("重置配对");root.addView(resetPairing,matchWrap());resetPairing.setOnClickListener(v->{getSharedPreferences("settings",MODE_PRIVATE).edit().remove("pairing_token").apply();Toast.makeText(this,"已重置配对",Toast.LENGTH_SHORT).show();});
        TextView help=text("电脑连接本机 IP:27183，并输入配对码。请让手机与电脑处于同一局域网。",15,false);help.setPadding(0,dp(18),0,0);root.addView(help,matchWrap());
    }
    private void checkForUpdate(){
        HttpURLConnection connection=null;
        try{
            String current=getPackageManager().getPackageInfo(getPackageName(),0).versionName;
            connection=(HttpURLConnection)new URL("https://api.github.com/repos/foldloop/lanmirror/releases/latest").openConnection();
            connection.setRequestProperty("User-Agent","LanMirror/"+current);
            connection.setConnectTimeout(5000);
            connection.setReadTimeout(5000);
            if(connection.getResponseCode()!=HttpURLConnection.HTTP_OK)return;
            StringBuilder body=new StringBuilder();
            try(BufferedReader reader=new BufferedReader(new InputStreamReader(connection.getInputStream(),StandardCharsets.UTF_8))){
                String line;
                while((line=reader.readLine())!=null)body.append(line);
            }
            String tag=new JSONObject(body.toString()).getString("tag_name");
            String version=tag.replaceFirst("^[vV]","");
            if(isNewer(version,current))runOnUiThread(()->showUpdate(version,tag));
        }catch(Exception ignored){
        }finally{
            if(connection!=null)connection.disconnect();
        }
    }
    private static boolean isNewer(String version,String current){
        if(!version.matches("[0-9]+(\\.[0-9]+){2}"))return false;
        String[] latest=version.split("\\.");
        String[] installed=current.split("\\.");
        for(int index=0;index<latest.length;index++){
            int comparison=Integer.compare(Integer.parseInt(latest[index]),Integer.parseInt(installed[index]));
            if(comparison!=0)return comparison>0;
        }
        return false;
    }
    private void showUpdate(String version,String tag){
        if(isFinishing()||isDestroyed())return;
        Uri page=Uri.parse("https://github.com/foldloop/lanmirror/releases/tag/"+tag);
        update.setText("发现新版本 v"+version+"，点击下载");
        update.setOnClickListener(view->{
            try{startActivity(new Intent(Intent.ACTION_VIEW,page));}
            catch(ActivityNotFoundException ignored){}
        });
        update.setVisibility(View.VISIBLE);
    }
    private void toggleProjection(){if(MirrorService.running){startService(new Intent(this,MirrorService.class).setAction(MirrorService.ACTION_STOP));refresh();return;}waitingProjection=true;if(checkSelfPermission(Manifest.permission.RECORD_AUDIO)!=PackageManager.PERMISSION_GRANTED){requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO},AUDIO_REQUEST);return;}requestProjection();}
    private void requestProjection(){MediaProjectionManager manager=(MediaProjectionManager)getSystemService(MEDIA_PROJECTION_SERVICE);Intent capture=Build.VERSION.SDK_INT>=34?manager.createScreenCaptureIntent(MediaProjectionConfig.createConfigForDefaultDisplay()):manager.createScreenCaptureIntent();startActivityForResult(capture,CAPTURE_REQUEST);}
    @Override public void onRequestPermissionsResult(int request,String[] permissions,int[] results){super.onRequestPermissionsResult(request,permissions,results);if(request==AUDIO_REQUEST)requestProjection();}
    @Override protected void onActivityResult(int request,int result,Intent data){super.onActivityResult(request,result,data);if(request==CAPTURE_REQUEST){waitingProjection=false;if(result==RESULT_OK&&data!=null){Intent service=new Intent(this,MirrorService.class).setAction(MirrorService.ACTION_START).putExtra("resultCode",result).putExtra("resultData",data).putExtra("profile",getSharedPreferences("settings",MODE_PRIVATE).getString("profile","balanced"));if(Build.VERSION.SDK_INT>=26)startForegroundService(service);else startService(service);}refresh();}}
    @Override protected void onResume(){super.onResume();uiHandler.removeCallbacks(refreshTask);uiHandler.post(refreshTask);}
    @Override protected void onPause(){uiHandler.removeCallbacks(refreshTask);super.onPause();}
    static void refreshVisible(){MainActivity activity=visible;if(activity!=null)activity.runOnUiThread(activity::refresh);}
    @Override protected void onDestroy(){if(visible==this)visible=null;super.onDestroy();}
    private void refresh(){if(status==null)return;boolean active=MirrorService.running;status.setText(active?"状态：正在投屏":"状态："+(waitingProjection?"等待系统授权":"未启动"));ip.setText("手机 IP："+localIp());code.setText(active?MirrorService.pairingCode:"------");toggle.setText(active?"停止投屏":"开始投屏");refreshAccessibility();}
    private void refreshAccessibility(){
        boolean connected=MirrorAccessibilityService.instance!=null;
        accessibility.setText("无障碍服务："+(connected?"已开启，已连接":accessibilitySetting()));
        access.setVisibility(connected?View.GONE:View.VISIBLE);
        accessHelp.setVisibility(connected?View.GONE:View.VISIBLE);
    }
    private String accessibilitySetting(){
        try{
            String enabled=Settings.Secure.getString(getContentResolver(),Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES);
            ComponentName target=new ComponentName(this,MirrorAccessibilityService.class);
            if(enabled!=null){
                for(String entry:enabled.split(":")){
                    if(target.equals(ComponentName.unflattenFromString(entry)))return "已开启，服务未连接";
                }
            }
            return "未开启";
        }catch(RuntimeException failure){
            return "无法读取开关状态，服务未连接";
        }
    }
    private String localIp(){try{Enumeration<NetworkInterface> interfaces=NetworkInterface.getNetworkInterfaces();List<NetworkInterface> ordered=Collections.list(interfaces);Collections.sort(ordered,(a,b)->Boolean.compare(!a.getName().startsWith("wlan"),!b.getName().startsWith("wlan")));for(NetworkInterface n:ordered){Enumeration<InetAddress> addresses=n.getInetAddresses();while(addresses.hasMoreElements()){InetAddress a=addresses.nextElement();if(!a.isLoopbackAddress()&&a instanceof Inet4Address)return a.getHostAddress();}}}catch(Exception e){android.util.Log.d("LanMirror","IP lookup failed",e);}return "不可用";}
    private TextView text(String s,int size,boolean bold){TextView t=new TextView(this);t.setText(s);t.setTextColor(Color.WHITE);t.setTextSize(size);if(bold)t.setTypeface(null,1);return t;}
    private LinearLayout.LayoutParams matchWrap(){return new LinearLayout.LayoutParams(-1,-2);}
    private int dp(int v){return (int)(v*getResources().getDisplayMetrics().density+.5f);}
}
