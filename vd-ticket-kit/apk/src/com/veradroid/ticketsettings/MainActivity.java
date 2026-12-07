// SPDX-License-Identifier: GPL-3.0-or-later
package com.veradroid.ticketsettings;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Environment;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.Map;

public class MainActivity extends Activity {
    private static final String DIR_NAME = "Screensaver";
    private static final String CONF_NAME = "vd-ticket.conf";
    private static final String PRUNE_NAME = "vd-ticket.prune";

    private static final String[] STYLE_KEYS = {"receipt", "card", "ticket"};
    private static final String[] STYLE_LABELS = {"极简小票", "阅读卡片", "经典书票"};

    private static final String[] SIZES = {"L", "M", "S"};
    private static final String[] SIZE_LABELS = {"大 (L)", "中 (M)", "小 (S)"};

    private static final String[] POS_KEYS = {"tl", "tc", "tr", "ml", "center", "mr", "bl", "bc", "br"};
    private static final String[] POS_LABELS = {"左上", "中上", "右上", "左中", "居中", "右中", "左下", "中下", "右下"};

    private static final String[] BG_KEYS = {"reading", "black", "bing"};
    private static final String[] BG_LABELS = {"半透阅读页", "纯黑", "必应壁纸"};

    private static final int[] KEEP_VALS = {10, 20, 30, 50};
    private static final int[] DAY_VALS = {14, 30, 60, 0};
    private static final String[] DAY_LABELS = {"14天", "30天", "60天", "不限"};

    private CheckBox cbEnabled;
    private RadioGroup rgStyle, rgSize, rgBg, rgKeep, rgDays;
    private int selectedPosIdx = 8;
    private Button[] posBtns = new Button[9];
    private SeekBar sbOpacity;
    private TextView tvOpacity, tvStatus;

    private int dp(int v) {
        return (int) TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    private File sharedDir() {
        File ext = Environment.getExternalStorageDirectory();
        File d = new File(ext, DIR_NAME);
        if (!d.exists()) d.mkdirs();
        return d;
    }

    private Map<String, String> loadConf() {
        Map<String, String> m = new LinkedHashMap<String, String>();
        m.put("ENABLED", "1");
        m.put("STYLE", "receipt");
        m.put("SIZE", "L");
        m.put("POS", "center");
        m.put("BG", "reading");
        m.put("BG_OPACITY", "200");
        m.put("CACHE_KEEP", "20");
        m.put("CACHE_DAYS", "30");

        File f = new File(sharedDir(), CONF_NAME);
        if (!f.isFile()) return m;
        BufferedReader br = null;
        try {
            br = new BufferedReader(new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8));
            String line;
            while ((line = br.readLine()) != null) {
                line = line.trim();
                if (line.isEmpty() || line.startsWith("#")) continue;
                int eq = line.indexOf('=');
                if (eq <= 0) continue;
                m.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
            }
        } catch (Exception ignored) {
        } finally {
            try { if (br != null) br.close(); } catch (Exception ignored) {}
        }
        return m;
    }

    private boolean writeAtomic(File target, String content) {
        File tmp = new File(target.getParentFile(), target.getName() + ".tmp");
        FileOutputStream fos = null;
        try {
            fos = new FileOutputStream(tmp, false);
            fos.write(content.getBytes(StandardCharsets.UTF_8));
            fos.flush();
            try { fos.getFD().sync(); } catch (Exception ignored) {}
            fos.close();
            fos = null;
            if (target.exists() && !target.delete()) {
                // renameTo on POSIX/vfat still replaces in most cases
            }
            if (tmp.renameTo(target)) return true;
            // fallback copy if cross-fs
            fos = new FileOutputStream(target, false);
            fos.write(content.getBytes(StandardCharsets.UTF_8));
            fos.flush();
            try { fos.getFD().sync(); } catch (Exception ignored) {}
            return true;
        } catch (Exception e) {
            return false;
        } finally {
            try { if (fos != null) fos.close(); } catch (Exception ignored) {}
            if (tmp.exists()) tmp.delete();
        }
    }

    private TextView makeSection(String title) {
        TextView tv = new TextView(this);
        tv.setText(title);
        tv.setTextColor(Color.BLACK);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(16);
        lp.bottomMargin = dp(6);
        tv.setLayoutParams(lp);
        return tv;
    }

    private RadioGroup makeRadioRow(String[] labels, int selectedIdx) {
        RadioGroup rg = new RadioGroup(this);
        rg.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < labels.length; i++) {
            RadioButton rb = new RadioButton(this);
            rb.setId(View.generateViewId());
            rb.setText(labels[i]);
            rb.setTextColor(Color.BLACK);
            rb.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
            rb.setPadding(dp(4), dp(6), dp(14), dp(6));
            rb.setTag(Integer.valueOf(i));
            rg.addView(rb);
            if (i == selectedIdx) rg.check(rb.getId());
        }
        return rg;
    }

    private int getSelectedIndex(RadioGroup rg) {
        int id = rg.getCheckedRadioButtonId();
        View v = rg.findViewById(id);
        if (v != null && v.getTag() instanceof Integer) {
            return ((Integer) v.getTag()).intValue();
        }
        return 0;
    }

    private int indexOfStr(String[] arr, String val, int def) {
        for (int i = 0; i < arr.length; i++) {
            if (arr[i].equals(val)) return i;
        }
        return def;
    }

    private int indexOfInt(int[] arr, int val, int def) {
        for (int i = 0; i < arr.length; i++) {
            if (arr[i] == val) return i;
        }
        return def;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        Map<String, String> conf = loadConf();
        boolean enabled = !"0".equals(conf.get("ENABLED"));
        int styleIdx = indexOfStr(STYLE_KEYS, conf.get("STYLE"), 0);
        int sizeIdx = indexOfStr(SIZES, conf.get("SIZE"), 1);
        String posRaw = conf.get("POS");
        if ("top".equals(posRaw)) posRaw = "tc";
        else if ("bottom".equals(posRaw)) posRaw = "bc";
        selectedPosIdx = indexOfStr(POS_KEYS, posRaw, 8);
        int bgIdx = indexOfStr(BG_KEYS, conf.get("BG"), 0);
        int opacity = 200;
        try { opacity = Integer.parseInt(conf.get("BG_OPACITY")); } catch (Exception ignored) {}
        if (opacity < 160) opacity = 160;
        if (opacity > 245) opacity = 245;

        int keepVal = 20;
        try { keepVal = Integer.parseInt(conf.get("CACHE_KEEP")); } catch (Exception ignored) {}
        int keepIdx = indexOfInt(KEEP_VALS, keepVal, 1);

        int dayVal = 30;
        try { dayVal = Integer.parseInt(conf.get("CACHE_DAYS")); } catch (Exception ignored) {}
        int dayIdx = indexOfInt(DAY_VALS, dayVal, 1);

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.WHITE);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(20), dp(16), dp(20), dp(24));
        root.setBackgroundColor(Color.WHITE);

        TextView header = new TextView(this);
        header.setText("阅读书票锁屏设置");
        header.setTextColor(Color.BLACK);
        header.setTypeface(Typeface.DEFAULT_BOLD);
        header.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        root.addView(header);

        cbEnabled = new CheckBox(this);
        cbEnabled.setText("启用阅读书票锁屏");
        cbEnabled.setTextColor(Color.BLACK);
        cbEnabled.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        cbEnabled.setChecked(enabled);
        LinearLayout.LayoutParams cbLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        cbLp.topMargin = dp(14);
        cbEnabled.setLayoutParams(cbLp);
        root.addView(cbEnabled);

        root.addView(makeSection("锁屏样式"));
        rgStyle = makeRadioRow(STYLE_LABELS, styleIdx);
        root.addView(rgStyle);

        root.addView(makeSection("尺寸大小"));
        rgSize = makeRadioRow(SIZE_LABELS, sizeIdx);
        root.addView(rgSize);

        root.addView(makeSection("显示位置（九宫格）"));
        LinearLayout grid = new LinearLayout(this);
        grid.setOrientation(LinearLayout.VERTICAL);
        for (int r = 0; r < 3; r++) {
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            for (int c = 0; c < 3; c++) {
                final int idx = r * 3 + c;
                Button b = new Button(this);
                b.setText(POS_LABELS[idx]);
                b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
                LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
                blp.setMargins(dp(3), dp(3), dp(3), dp(3));
                b.setLayoutParams(blp);
                b.setOnClickListener(new View.OnClickListener() {
                    @Override public void onClick(View v) {
                        selectedPosIdx = idx;
                        refreshPosGrid();
                    }
                });
                posBtns[idx] = b;
                row.addView(b);
            }
            grid.addView(row);
        }
        refreshPosGrid();
        root.addView(grid);

        root.addView(makeSection("背景模式"));
        rgBg = makeRadioRow(BG_LABELS, bgIdx);
        root.addView(rgBg);

        root.addView(makeSection("阅读页遮罩透明度（推荐 190 - 230）"));
        tvOpacity = new TextView(this);
        tvOpacity.setTextColor(Color.DKGRAY);
        tvOpacity.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        tvOpacity.setText("当前值: " + opacity + " / 255");
        root.addView(tvOpacity);

        sbOpacity = new SeekBar(this);
        sbOpacity.setMax(245 - 160);
        sbOpacity.setProgress(opacity - 160);
        sbOpacity.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int p, boolean fromUser) {
                tvOpacity.setText("当前值: " + (160 + p) + " / 255");
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        root.addView(sbOpacity);

        root.addView(makeSection("封面缓存：最近保留本数"));
        String[] keepLabels = new String[KEEP_VALS.length];
        for (int i = 0; i < KEEP_VALS.length; i++) keepLabels[i] = KEEP_VALS[i] + "本";
        rgKeep = makeRadioRow(keepLabels, keepIdx);
        root.addView(rgKeep);

        root.addView(makeSection("封面缓存：自动清理天数"));
        rgDays = makeRadioRow(DAY_LABELS, dayIdx);
        root.addView(rgDays);

        LinearLayout btnRow = new LinearLayout(this);
        btnRow.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams brLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        brLp.topMargin = dp(22);
        btnRow.setLayoutParams(brLp);

        Button btnSave = new Button(this);
        btnSave.setText("保存设置（下次锁屏生效）");
        btnSave.setTextColor(Color.WHITE);
        btnSave.setBackgroundColor(Color.BLACK);
        btnSave.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17);
        btnSave.setPadding(dp(12), dp(12), dp(12), dp(12));
        btnSave.setOnClickListener(new View.OnClickListener() {
            @Override public void onClick(View v) {
                saveSettings();
            }
        });
        btnRow.addView(btnSave);

        Button btnPrune = new Button(this);
        btnPrune.setText("清理旧封面缓存（保留当前在读）");
        btnPrune.setTextColor(Color.BLACK);
        btnPrune.setBackgroundColor(Color.LTGRAY);
        btnPrune.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        btnPrune.setPadding(dp(12), dp(10), dp(12), dp(10));
        LinearLayout.LayoutParams pLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        pLp.topMargin = dp(12);
        btnPrune.setLayoutParams(pLp);
        btnPrune.setOnClickListener(new View.OnClickListener() {
            @Override public void onClick(View v) {
                triggerPrune();
            }
        });
        btnRow.addView(btnPrune);

        root.addView(btnRow);

        tvStatus = new TextView(this);
        tvStatus.setTextColor(Color.DKGRAY);
        tvStatus.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        tvStatus.setGravity(Gravity.CENTER_HORIZONTAL);
        LinearLayout.LayoutParams stLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        stLp.topMargin = dp(14);
        tvStatus.setLayoutParams(stLp);
        tvStatus.setText("配置路径: /sdcard/" + DIR_NAME + "/" + CONF_NAME);
        root.addView(tvStatus);

        scroll.addView(root);
        setContentView(scroll);
    }

    private void refreshPosGrid() {
        for (int i = 0; i < 9; i++) {
            if (posBtns[i] == null) continue;
            if (i == selectedPosIdx) {
                posBtns[i].setBackgroundColor(Color.BLACK);
                posBtns[i].setTextColor(Color.WHITE);
            } else {
                posBtns[i].setBackgroundColor(Color.LTGRAY);
                posBtns[i].setTextColor(Color.BLACK);
            }
        }
    }

    private void saveSettings() {
        StringBuilder sb = new StringBuilder();
        sb.append("# Written atomically by TicketSettings APK\n");
        sb.append("ENABLED=").append(cbEnabled.isChecked() ? "1" : "0").append("\n");
        sb.append("STYLE=").append(STYLE_KEYS[getSelectedIndex(rgStyle)]).append("\n");
        sb.append("SIZE=").append(SIZES[getSelectedIndex(rgSize)]).append("\n");
        sb.append("POS=").append(POS_KEYS[selectedPosIdx]).append("\n");
        sb.append("BG=").append(BG_KEYS[getSelectedIndex(rgBg)]).append("\n");
        sb.append("BG_OPACITY=").append(160 + sbOpacity.getProgress()).append("\n");
        sb.append("CACHE_KEEP=").append(KEEP_VALS[getSelectedIndex(rgKeep)]).append("\n");
        sb.append("CACHE_DAYS=").append(DAY_VALS[getSelectedIndex(rgDays)]).append("\n");

        File target = new File(sharedDir(), CONF_NAME);
        if (writeAtomic(target, sb.toString())) {
            tvStatus.setText("已保存配置，下次锁屏生效");
            Toast.makeText(this, "已保存，下次锁屏生效", Toast.LENGTH_SHORT).show();
        } else {
            tvStatus.setText("保存失败，请检查存储权限");
            Toast.makeText(this, "保存失败", Toast.LENGTH_SHORT).show();
        }
    }

    private void triggerPrune() {
        File flag = new File(sharedDir(), PRUNE_NAME);
        if (writeAtomic(flag, "1\n")) {
            tvStatus.setText("已提交安全清理任务，下次锁屏自动清理旧封面（保留当前在读）");
            Toast.makeText(this, "已标记，下次锁屏自动清理旧封面", Toast.LENGTH_SHORT).show();
        } else {
            tvStatus.setText("写入清理标记失败");
            Toast.makeText(this, "操作失败", Toast.LENGTH_SHORT).show();
        }
    }
}
