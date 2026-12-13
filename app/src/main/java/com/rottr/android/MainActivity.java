package com.rottr.android;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.view.Gravity;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;

/** Launcher: pick the owner's ROTTR.exe, verify it with the native
 *  census, and report. Game boot lands here as the AOT runtime grows;
 *  this build proves import + census on device. No JIT anywhere. */
public class MainActivity extends Activity {
    static { System.loadLibrary("rottr_aot"); }
    private native String nativeCensus(String path);
    private TextView log;
    private static final int PICK_EXE = 1;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER_HORIZONTAL);
        root.setPadding(48, 48, 48, 48);
        root.setBackgroundColor(0xFF10241C);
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
        log = new TextView(this);
        log.setTextColor(0xFFC9A227); log.setTextSize(14);
        log.setText("Status: census stage. Pick your own Steam ROTTR.exe "
            + "(Denuvo-free build). Nothing is uploaded; the file stays "
            + "in app storage.");
        ScrollView sv = new ScrollView(this); sv.addView(log);
        root.addView(sv);
        setContentView(root);
        File existing = new File(getFilesDir(), "ROTTR.exe");
        if (existing.exists()) log.setText(nativeCensus(existing.getAbsolutePath()));
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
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
