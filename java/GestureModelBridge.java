package com.oculus.sdk.xrhandsfb;

import android.content.Context;
import android.util.Log;

import org.pytorch.IValue;
import org.pytorch.LiteModuleLoader;
import org.pytorch.Module;
import org.pytorch.Tensor;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;

/** Loads the packaged Lite model once and exposes a small NativeActivity/JNI bridge. */
final class GestureModelBridge {
    private static final String TAG = "HandGestureModel";
    private static final String MODEL_ASSET = "gesture_lr.ptl";
    private static final int FEATURE_COUNT = 30;
    private Module module;

    synchronized String load(Context context) {
        try {
            String path = copyAsset(context, MODEL_ASSET);
            module = LiteModuleLoader.load(path);
            return "";
        } catch (Throwable error) {
            module = null;
            Log.e(TAG, "Could not load " + MODEL_ASSET, error);
            return error.toString();
        }
    }

    synchronized int predict(float[] features) {
        if (module == null || features == null || features.length != FEATURE_COUNT) return -1;
        try {
            Tensor input = Tensor.fromBlob(features, new long[]{1, FEATURE_COUNT});
            Tensor output = module.forward(IValue.from(input)).toTensor();
            float[] logits = output.getDataAsFloatArray();
            if (logits.length != 11) return -1;
            int best = 0;
            for (int i = 1; i < logits.length; ++i) if (logits[i] > logits[best]) best = i;
            return best;
        } catch (Throwable error) {
            Log.e(TAG, "Inference failed", error);
            return -1;
        }
    }

    private static String copyAsset(Context context, String name) throws IOException {
        File target = new File(context.getFilesDir(), name);
        if (target.isFile() && target.length() > 0) return target.getAbsolutePath();
        File temporary = new File(context.getFilesDir(), name + ".tmp");
        try (InputStream input = context.getAssets().open(name);
             FileOutputStream output = new FileOutputStream(temporary)) {
            byte[] buffer = new byte[16 * 1024];
            int count;
            while ((count = input.read(buffer)) != -1) output.write(buffer, 0, count);
            output.getFD().sync();
        }
        if (!temporary.renameTo(target)) throw new IOException("Could not install model asset");
        return target.getAbsolutePath();
    }
}
