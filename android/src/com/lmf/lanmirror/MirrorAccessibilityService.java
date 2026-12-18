package com.lmf.lanmirror;

import android.accessibilityservice.*;
import android.content.*;
import android.content.ClipData;
import android.graphics.Path;
import android.graphics.Rect;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.WindowManager;
import android.view.accessibility.*;
import java.util.LinkedHashMap;
import java.util.Map;
import org.json.JSONObject;

public final class MirrorAccessibilityService extends AccessibilityService {
    public static volatile MirrorAccessibilityService instance;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Map<Integer, Finger> fingers = new LinkedHashMap<>();
    private final Map<Integer, Finger> queuedStarts = new LinkedHashMap<>();
    private float scaleX, scaleY;
    private boolean strokeBusy;

    private static final class Finger {
        float x, y, pendingX, pendingY;
        boolean hasPending, ended, terminalInFlight;
        GestureDescription.StrokeDescription stroke;

        Finger(float x, float y) { this.x = x; this.y = y; }
    }

    @Override protected void onServiceConnected(){
        try {
            super.onServiceConnected();
            instance=this;
            refreshScale();
        } catch(Throwable failure) {
            Log.e("LanMirror","Accessibility initialization failed",failure);
        }
    }
    @Override public boolean onUnbind(Intent intent){
        if(instance==this)instance=null;
        return super.onUnbind(intent);
    }
    @Override public void onAccessibilityEvent(AccessibilityEvent event){}
    @Override public void onInterrupt(){main.post(this::resetStroke);}
    @Override public void onDestroy(){if(instance==this)instance=null;main.post(this::resetStroke);super.onDestroy();}
    private void refreshScale(){
        try {
            if(Build.VERSION.SDK_INT>=30){
                WindowManager manager=getSystemService(WindowManager.class);
                if(manager!=null){
                    Rect bounds=manager.getCurrentWindowMetrics().getBounds();
                    if(bounds.width()>0 && bounds.height()>0){
                        scaleX=bounds.width();
                        scaleY=bounds.height();
                        return;
                    }
                }
            }
        } catch(Throwable failure) {
            Log.w("LanMirror","Window metrics unavailable; using resources",failure);
        }
        try {
            DisplayMetrics metrics=getResources().getDisplayMetrics();
            if(metrics.widthPixels>0 && metrics.heightPixels>0){
                scaleX=metrics.widthPixels;
                scaleY=metrics.heightPixels;
            }
        } catch(Throwable failure) {
            Log.w("LanMirror","Resource display metrics unavailable",failure);
        }
    }
    private float x(JSONObject o,String key)throws Exception{return (float)Math.max(0,Math.min(1,o.getDouble(key)))*scaleX;}
    private float y(JSONObject o,String key)throws Exception{return (float)Math.max(0,Math.min(1,o.getDouble(key)))*scaleY;}
    public static void dispatch(JSONObject command){MirrorAccessibilityService service=instance;if(service!=null)service.main.post(()->{try{service.handle(command);}catch(Exception e){android.util.Log.d("LanMirror","Accessibility command failed",e);}});}
    private void handle(JSONObject o)throws Exception{String action=o.optString("action");
        if(!action.equals("global") && !action.equals("text") && !action.equals("key")){
            refreshScale();
            if(scaleX<=0 || scaleY<=0)return;
        }
        switch(action){
        case "tap":case "long_press": {if(!hasActiveStroke()){Path p=new Path();p.moveTo(x(o,"x"),y(o,"y"));long duration=action.equals("tap")?60:Math.max(100,o.optLong("durationMs",600));dispatchGesture(new GestureDescription.Builder().addStroke(new GestureDescription.StrokeDescription(p,0,duration)).build(),null,null);}break;}
        case "swipe": {if(!hasActiveStroke()){Path p=new Path();p.moveTo(x(o,"x1"),y(o,"y1"));p.lineTo(x(o,"x2"),y(o,"y2"));dispatchGesture(new GestureDescription.Builder().addStroke(new GestureDescription.StrokeDescription(p,0,Math.max(1,o.optLong("durationMs",300)))).build(),null,null);}break;}
        case "stroke_start": startStroke(o.optInt("id",0),x(o,"x"),y(o,"y"));break;
        case "stroke_move": updateStroke(o.optInt("id",0),x(o,"x"),y(o,"y"),false);break;
        case "stroke_end": updateStroke(o.optInt("id",0),x(o,"x"),y(o,"y"),true);break;
        case "global": {String n=o.optString("name");int g="back".equals(n)?GLOBAL_ACTION_BACK:"home".equals(n)?GLOBAL_ACTION_HOME:"recents".equals(n)?GLOBAL_ACTION_RECENTS:"notifications".equals(n)?GLOBAL_ACTION_NOTIFICATIONS:-1;if(g!=-1)performGlobalAction(g);break;}
        case "text": {String text=o.optString("text","");((android.content.ClipboardManager)getSystemService(CLIPBOARD_SERVICE)).setPrimaryClip(ClipData.newPlainText("",text));AccessibilityNodeInfo root=getRootInActiveWindow();if(root!=null){AccessibilityNodeInfo focus=root.findFocus(AccessibilityNodeInfo.FOCUS_INPUT);if(focus!=null)focus.performAction(AccessibilityNodeInfo.ACTION_PASTE);root.recycle();}break;}
        case "key": {String n=o.optString("name");AccessibilityNodeInfo root=getRootInActiveWindow();if(root!=null){AccessibilityNodeInfo focus=root.findFocus(AccessibilityNodeInfo.FOCUS_INPUT);if("backspace".equals(n)&&focus!=null){CharSequence v=focus.getText();if(v!=null&&v.length()>0){android.os.Bundle b=new android.os.Bundle();b.putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE,v.subSequence(0,v.length()-1));focus.performAction(AccessibilityNodeInfo.ACTION_SET_TEXT,b);}}else if("enter".equals(n)&&focus!=null){boolean done=Build.VERSION.SDK_INT>=30&&focus.performAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_IME_ENTER.getId());if(!done)pasteNewline();}root.recycle();}break;}
        default:break;
    }}
    private void startStroke(int id,float x,float y){if(!validId(id))return;Finger current=fingers.get(id);if(current!=null){current.pendingX=current.hasPending?current.pendingX:current.x;current.pendingY=current.hasPending?current.pendingY:current.y;current.hasPending=true;current.ended=true;queuedStarts.put(id,new Finger(x,y));}else{fingers.put(id,new Finger(x,y));}dispatchNextStroke();}
    private void updateStroke(int id,float x,float y,boolean end){if(!validId(id))return;Finger finger=fingers.get(id);if(finger==null||finger.ended)return;finger.pendingX=x;finger.pendingY=y;finger.hasPending=true;if(end)finger.ended=true;dispatchNextStroke();}
    private boolean validId(int id){return id>=0&&id<=9;}
    private final GestureResultCallback strokeCallback=new GestureResultCallback(){@Override public void onCompleted(GestureDescription gesture){strokeBusy=false;java.util.ArrayList<Integer> completed=new java.util.ArrayList<>();for(Map.Entry<Integer,Finger> entry:fingers.entrySet())if(entry.getValue().terminalInFlight)completed.add(entry.getKey());for(Integer id:completed){fingers.remove(id);Finger queued=queuedStarts.remove(id);if(queued!=null)fingers.put(id,queued);}dispatchNextStroke();}@Override public void onCancelled(GestureDescription gesture){resetStroke();}};
    private void dispatchNextStroke(){
        if(strokeBusy||fingers.isEmpty())return;
        GestureDescription.Builder builder=new GestureDescription.Builder();
        boolean added=false;
        try{
            for(Finger finger:fingers.values()){
                if(finger.terminalInFlight)continue;
                float nx=finger.hasPending?finger.pendingX:finger.x;
                float ny=finger.hasPending?finger.pendingY:finger.y;
                Path path=new Path();
                GestureDescription.StrokeDescription next;
                long duration=finger.hasPending||finger.ended?16:100;
                if(finger.stroke==null){path.moveTo(finger.x,finger.y);path.lineTo(nx,ny);next=new GestureDescription.StrokeDescription(path,0,duration,!finger.ended);}
                else{path.moveTo(finger.x,finger.y);path.lineTo(nx,ny);next=finger.stroke.continueStroke(path,0,duration,!finger.ended);}
                builder.addStroke(next);added=true;
                finger.stroke=next;finger.x=nx;finger.y=ny;finger.hasPending=false;
                if(finger.ended)finger.terminalInFlight=true;
            }
            if(!added){fingers.clear();return;}
            strokeBusy=true;
            if(!dispatchGesture(builder.build(),strokeCallback,null))resetStroke();
        }catch(IllegalStateException|IllegalArgumentException e){resetStroke();}
    }
    private boolean hasActiveStroke(){return strokeBusy||!fingers.isEmpty();}
    public static void endAllStrokes(){MirrorAccessibilityService service=instance;if(service!=null)service.main.post(service::finishAllStrokes);}
    private void finishAllStrokes(){queuedStarts.clear();for(Finger finger:fingers.values()){finger.pendingX=finger.hasPending?finger.pendingX:finger.x;finger.pendingY=finger.hasPending?finger.pendingY:finger.y;finger.hasPending=true;finger.ended=true;}dispatchNextStroke();}
    private void resetStroke(){fingers.clear();queuedStarts.clear();strokeBusy=false;}
    private void pasteNewline(){((android.content.ClipboardManager)getSystemService(CLIPBOARD_SERVICE)).setPrimaryClip(ClipData.newPlainText("","\n"));AccessibilityNodeInfo root=getRootInActiveWindow();if(root!=null){AccessibilityNodeInfo f=root.findFocus(AccessibilityNodeInfo.FOCUS_INPUT);if(f!=null)f.performAction(AccessibilityNodeInfo.ACTION_PASTE);root.recycle();}}
}
