package com.rottr.android;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.view.Gravity;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;

/** Launcher + device execution gate. Pick the owner's ROTTR.exe,
 *  verify it with the native census, then run the execution gate:
 *  harvest + HLE coverage + DXVK device/swapchain/Present on the
 *  real surface. Guest code is entered only when the gate passes;
 *  until then it reports every blocker. No JIT anywhere. */
public class MainActivity extends Activity
        implements SurfaceHolder.Callback {
    static { System.loadLibrary("rottr_aot"); }
    private native String nativeCensus(String path);
    private native String nativeExecutionGate(String exePath,
                                              Surface surface,
                                              String nativeLibDir,
                                              String filesDir);
    private TextView log;
    private Button gateButton;
    private Surface surface;
    private static final int PICK_EXE = 1;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        FrameLayout frame = new FrameLayout(this);
        SurfaceView surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        frame.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER_HORIZONTAL);
        root.setPadding(48, 48, 48, 48);
        root.setBackgroundColor(0xCC10241C);
        TextView title = new TextView(this);
        title.setText("RISE OF THE TOMB RAIDER\nAndroid AOT — no JIT, DX11");
        title.setTextColor(0xFFE8DCC0); title.setTextSize(24);
        title.setGravity(Gravity.CENTER);
        root.addView(title);
        Button pick = new Button(this);
        pick.setText("Choose ROTTR.exe");
        pick.setOnClickListener(v -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.setType("*/*"); i.addCategory(Intent.CATEGORY_OPENABLE);
            startActivityForResult(i, PICK_EXE);
        });
        root.addView(pick);
        gateButton = new Button(this);
        gateButton.setText("Run execution gate (DXVK device + swapchain)");
        gateButton.setEnabled(false);
        gateButton.setOnClickListener(v -> runGate());
        root.addView(gateButton);
        log = new TextView(this);
        log.setTextColor(0xFFC9A227); log.setTextSize(14);
        log.setText("Status: execution-gate stage. Pick your own "
            + "Steam ROTTR.exe (Denuvo-free build), then run the "
            + "gate. DXVK presents 60 clear frames on this surface "
            + "when the device path works. Nothing is uploaded.");
        ScrollView sv = new ScrollView(this); sv.addView(log);
        root.addView(sv);
        frame.addView(root, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        setContentView(frame);
        File existing = new File(getFilesDir(), "ROTTR.exe");
        if (existing.exists())
            log.setText(nativeCensus(existing.getAbsolutePath()));
    }

    private void runGate() {
        gateButton.setEnabled(false);
        log.setText("Running execution gate...");
        final Surface gateSurface = surface;
        new Thread(() -> {
            File exe = new File(getFilesDir(), "ROTTR.exe");
            String report = nativeExecutionGate(
                    exe.getAbsolutePath(), gateSurface,
                    getApplicationInfo().nativeLibraryDir,
                    getFilesDir().getAbsolutePath());
            runOnUiThread(() -> {
                log.setText(report);
                gateButton.setEnabled(surface != null);
            });
        }).start();
    }

    @Override public void surfaceCreated(SurfaceHolder holder) {
        surface = holder.getSurface();
        gateButton.setEnabled(true);
    }
    @Override public void surfaceChanged(SurfaceHolder holder,
                                         int format, int w, int h) {
        surface = holder.getSurface();
    }
    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        surface = null;
        gateButton.setEnabled(false);
    }

    @Override protected void onActivityResult(int req, int res,
                                              Intent data) {
        super.onActivityResult(req, res, data);
        if (req != PICK_EXE || res != RESULT_OK || data == null) return;
        Uri uri = data.getData();
        File out = new File(getFilesDir(), "ROTTR.exe");
        try (InputStream in = getContentResolver().openInputStream(uri);
             FileOutputStream fos = new FileOutputStream(out)) {
            byte[] buf = new byte[1 << 20]; int n;
            while ((n = in.read(buf)) > 0) fos.write(buf, 0, n);
            log.setText(nativeCensus(out.getAbsolutePath()));
        } catch (Exception e) {
            log.setText("Import failed: " + e.getMessage());
        }
    }
}
