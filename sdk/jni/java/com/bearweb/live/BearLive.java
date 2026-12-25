/*
 * BearWeb Live SDK — Android 桥接
 * Copyright (c) 2026 BearSearch
 * SPDX-License-Identifier: MIT
 * 完整许可见随包 LICENSE；可自由使用、修改、合并、再分发。
 */
package com.bearweb.live;

/**
 * BearWeb 实时检索内核（libbearlive.so）的 Android 桥接。
 *
 * 用法：
 *   BearLive.Result res = BearLive.search("大模型", 10, 0);
 *   for (BearLive.Item it : res.items) { ... }
 *
 * 对应 C ABI 见 include/bearlive.h；底层库版本见 {@link #version()}。
 */
public class BearLive {

    static {
        System.loadLibrary("bearlive");
    }

    /** 单条检索结果。 */
    public static class Item {
        public String title;
        public String url;
        public String site;
        public String date;
        public String snippet;
        public int score;
    }

    /** 一次检索的汇总结果。 */
    public static class Result {
        public int matched;
        public int feeds;
        public int docs;
        public long feedMs;
        public long ms;
        public Item[] items;
    }

    /** 库版本字符串，不发任何网络请求。 */
    public static native String version();

    /**
     * 实时检索（不依赖本地索引）。
     *
     * @param query  查询词
     * @param limit  最多返回条数
     * @param fetchN 前 N 条补抓正文（0 = 不抓）
     */
    public static native Result search(String query, int limit, int fetchN);

    /** 自定义订阅源；每行 "站名\tURL"，传 null 恢复内置列表。 */
    public static native int setFeeds(String lines);
}
