/*
 * BearWeb Live SDK — Android 示例
 * Copyright (c) 2026 BearSearch
 * SPDX-License-Identifier: MIT
 * 完整许可见随包 LICENSE；可自由使用、修改、合并、再分发。
 */
package com.bearweb.live.demo;

import android.app.Activity;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import com.bearweb.live.BearLive;

/**
 * BearWeb SDK 最小接入示例（纯代码 UI，无 XML）。
 *
 * 接入步骤：
 *   1. 把 bearweb-livelib.aar 复制到 app/libs/；
 *   2. app/build.gradle 依赖：
 *        implementation fileTree(dir: 'libs', include: ['*.aar'])
 *   3. AndroidManifest.xml 声明联网权限：
 *        <uses-permission android:name="android.permission.INTERNET"/>
 *
 * 注意：BearLive.search 是同步阻塞联网调用，必须放在后台线程，
 * 取回结果后再切回主线程更新 UI。
 */
public class MainActivity extends Activity {

    private TextView output;
    private final Handler main = new Handler(Looper.getMainLooper());

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(24, 24, 24, 24);

        TextView title = new TextView(this);
        title.setText("BearWeb SDK 示例");
        title.setTextSize(20);
        box.addView(title);

        ProgressBar bar = new ProgressBar(this);
        box.addView(bar);

        output = new TextView(this);
        output.setTextSize(14);
        output.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        box.addView(output);

        setContentView(box);

        new Thread(new Runnable() {
            @Override
            public void run() {
                final StringBuilder sb = new StringBuilder();
                try {
                    BearLive.Result res = BearLive.search("大模型", 10, 0);
                    sb.append("版本 ").append(BearLive.version())
                      .append("｜命中 ").append(res.matched)
                      .append("（").append(res.feeds).append(" 源 / ")
                      .append(res.docs).append(" 条）\n\n");
                    for (BearLive.Item it : res.items) {
                        sb.append("• ").append(it.title).append('\n');
                        sb.append("  ").append(it.site).append("  ")
                          .append(it.date).append('\n');
                        sb.append("  ").append(it.url).append('\n');
                    }
                } catch (Throwable t) {
                    sb.append("检索失败：").append(t.getMessage());
                }
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        output.setText(sb.toString());
                    }
                });
            }
        }).start();
    }
}
