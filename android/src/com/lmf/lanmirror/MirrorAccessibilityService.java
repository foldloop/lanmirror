package com.lmf.lanmirror;

import android.accessibilityservice.*;
import android.content.*;
import android.content.ClipData;
import android.graphics.Path;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.view.accessibility.*;
import org.json.JSONObject;

public final class MirrorAccessibilityService extends AccessibilityService {
    public static volatile MirrorAccessibilityService instance;
    private final Handler main = new Handler(Looper.getMainLooper());
    private GestureDescription.StrokeDescription activeStroke;
    private float scaleX, scaleY, strokeX, strokeY, pendingX, pendingY;
    private boolean strokeBusy, pendingMove, endPending;
    private float endX, endY;

    @Override protected void onServiceConnected(){instance=this;refreshScale();}
    @Override public void onAccessibilityEvent(AccessibilityEvent event){}
    @Override public void onInterrupt(){main.post(this::resetStroke);}
    @Override public void onDestroy(){instance=null;main.post(this::resetStroke);super.onDestroy();}
    private void refreshScale(){android.util.DisplayMetrics m=new android.util.DisplayMetrics();((android.view.WindowManager)getSystemService(WINDOW_SERVICE)).getDefaultDisplay().getRealMetrics(m);scaleX=m.widthPixels;scaleY=m.heightPixels;}
    private float x(JSONObject o,String key)throws Exception{return (float)Math.max(0,Math.min(1,o.getDouble(key)))*scaleX;}
    private float y(JSONObject o,String key)throws Exception{return (float)Math.max(0,Math.min(1,o.getDouble(key)))*scaleY;}
    public static void dispatch(JSONObject command){MirrorAccessibilityService service=instance;if(service!=null)service.main.post(()->{try{service.handle(command);}catch(Exception e){android.util.Log.d("LanMirror","Accessibility command failed",e);}});}
    private void handle(JSONObject o)throws Exception{refreshScale();String action=o.optString("action");switch(action){
        case "tap":case "long_press": {Path p=new Path();p.moveTo(x(o,"x"),y(o,"y"));long duration=action.equals("tap")?60:Math.max(100,o.optLong("durationMs",600));dispatchGesture(new GestureDescription.Builder().addStroke(new GestureDescription.StrokeDescription(p,0,duration)).build(),null,null);break;}
        case "swipe": {Path p=new Path();p.moveTo(x(o,"x1"),y(o,"y1"));p.lineTo(x(o,"x2"),y(o,"y2"));dispatchGesture(new GestureDescription.Builder().addStroke(new GestureDescription.StrokeDescription(p,0,Math.max(1,o.optLong("durationMs",300)))).build(),null,null);break;}
        case "stroke_start": startStroke(x(o,"x"),y(o,"y"));break;
        case "stroke_move": if(activeStroke!=null){pendingX=x(o,"x");pendingY=y(o,"y");pendingMove=true;dispatchNextStroke();}break;
        case "stroke_end": if(activeStroke!=null){endX=x(o,"x");endY=y(o,"y");endPending=true;pendingMove=false;dispatchNextStroke();}break;
        case "global": {String n=o.optString("name");int g="back".equals(n)?GLOBAL_ACTION_BACK:"home".equals(n)?GLOBAL_ACTION_HOME:"recents".equals(n)?GLOBAL_ACTION_RECENTS:"notifications".equals(n)?GLOBAL_ACTION_NOTIFICATIONS:-1;if(g!=-1)performGlobalAction(g);break;}
        case "text": {String text=o.optString("text","");((android.content.ClipboardManager)getSystemService(CLIPBOARD_SERVICE)).setPrimaryClip(ClipData.newPlainText("",text));AccessibilityNodeInfo root=getRootInActiveWindow();if(root!=null){AccessibilityNodeInfo focus=root.findFocus(AccessibilityNodeInfo.FOCUS_INPUT);if(focus!=null)focus.performAction(AccessibilityNodeInfo.ACTION_PASTE);root.recycle();}break;}
        case "key": {String n=o.optString("name");AccessibilityNodeInfo root=getRootInActiveWindow();if(root!=null){AccessibilityNodeInfo focus=root.findFocus(AccessibilityNodeInfo.FOCUS_INPUT);if("backspace".equals(n)&&focus!=null){CharSequence v=focus.getText();if(v!=null&&v.length()>0){android.os.Bundle b=new android.os.Bundle();b.putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE,v.subSequence(0,v.length()-1));focus.performAction(AccessibilityNodeInfo.ACTION_SET_TEXT,b);}}else if("enter".equals(n)&&focus!=null){boolean done=Build.VERSION.SDK_INT>=30&&focus.performAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_IME_ENTER.getId());if(!done)pasteNewline();}root.recycle();}break;}
        default:break;
    }}
    private void startStroke(float x,float y){resetStroke();strokeX=x;strokeY=y;Path path=new Path();path.moveTo(x,y);activeStroke=new GestureDescription.StrokeDescription(path,0,1,true);strokeBusy=true;dispatchGesture(new GestureDescription.Builder().addStroke(activeStroke).build(),strokeCallback,null);}
    private final GestureResultCallback strokeCallback=new GestureResultCallback(){@Override public void onCompleted(GestureDescription gesture){strokeBusy=false;dispatchNextStroke();}@Override public void onCancelled(GestureDescription gesture){resetStroke();}};
    private void dispatchNextStroke(){if(strokeBusy||activeStroke==null)return;if(pendingMove){float nx=pendingX,ny=pendingY;pendingMove=false;dispatchSegment(nx,ny,true);}else if(endPending){float nx=endX,ny=endY;endPending=false;dispatchSegment(nx,ny,false);}}
    private void dispatchSegment(float nx,float ny,boolean continuing){Path path=new Path();path.moveTo(strokeX,strokeY);path.lineTo(nx,ny);try{GestureDescription.StrokeDescription next=activeStroke.continueStroke(path,0,16,continuing);activeStroke=next;strokeX=nx;strokeY=ny;strokeBusy=true;if(!continuing)activeStroke=null;dispatchGesture(new GestureDescription.Builder().addStroke(next).build(),strokeCallback,null);}catch(IllegalStateException e){resetStroke();}}
    private void resetStroke(){activeStroke=null;strokeBusy=false;pendingMove=false;endPending=false;}
    private void pasteNewline(){((android.content.ClipboardManager)getSystemService(CLIPBOARD_SERVICE)).setPrimaryClip(ClipData.newPlainText("","\n"));AccessibilityNodeInfo root=getRootInActiveWindow();if(root!=null){AccessibilityNodeInfo f=root.findFocus(AccessibilityNodeInfo.FOCUS_INPUT);if(f!=null)f.performAction(AccessibilityNodeInfo.ACTION_PASTE);root.recycle();}}
}
