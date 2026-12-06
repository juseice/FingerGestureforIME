package com.oculus.sdk.xrhandsfb;

import android.app.NativeActivity;
import android.media.AudioManager;
import android.media.ToneGenerator;
import android.os.Build;
import android.os.VibrationEffect;
import android.os.Vibrator;

public class MainActivity extends NativeActivity {
    private final GestureModelBridge gestureModel = new GestureModelBridge();
    private ToneGenerator toneGenerator;

    public String loadGestureModel() {
        return gestureModel.load(this);
    }

    public int predictGesture(float[] features) {
        return gestureModel.predict(features);
    }

    public void playGestureFeedback(boolean correct) {
        if (toneGenerator == null) toneGenerator = new ToneGenerator(AudioManager.STREAM_MUSIC, 90);
        toneGenerator.startTone(correct ? ToneGenerator.TONE_PROP_ACK : ToneGenerator.TONE_PROP_NACK,
                correct ? 160 : 260);
        if (correct) {
            return;
        }
        Vibrator vibrator = (Vibrator) getSystemService(VIBRATOR_SERVICE);
        if (vibrator == null || !vibrator.hasVibrator()) return;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            vibrator.vibrate(VibrationEffect.createOneShot(120, VibrationEffect.DEFAULT_AMPLITUDE));
        } else {
            vibrator.vibrate(120);
        }
    }

    @Override
    protected void onDestroy() {
        if (toneGenerator != null) {
            toneGenerator.release();
            toneGenerator = null;
        }
        super.onDestroy();
    }
}
