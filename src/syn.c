#include "common.h"

/* ================= 同义词兜底 =================
 * 中文 AI 报道里，"大模型"和"LLM"、"多模态"和"multimodal"是同一件事，
 * 但倒排索引不知道。结果是：搜 "LLM 对齐" 只能命中少数几篇标题里也写 LLM 的文章。
 *
 * 这里做的不是"查询扩展"（那会把正常查询的相关性搅乱），而是**兜底**：
 * 只有当原查询命中太少（< 8 条）时，才拿同义词重查一遍，命中更多就采用。
 * 正常查询完全不受影响。 */

typedef struct {
    const char *alts[5];   /* 一组互等价的写法，NULL 结尾 */
} SynGroup;

static const SynGroup SYN[] = {
    { { "大模型", "LLM", "大语言模型", "large language model", NULL } },
    { { "人工智能", "AI", "artificial intelligence", NULL } },
    { { "机器学习", "machine learning", "ML", NULL } },
    { { "深度学习", "deep learning", NULL } },
    { { "神经网络", "neural network", NULL } },
    { { "多模态", "multimodal", "multi-modal", NULL } },
    { { "预训练", "pretraining", "pre-training", NULL } },
    { { "微调", "fine-tune", "finetune", "fine-tuning", NULL } },
    { { "提示词", "prompt", "prompts", NULL } },
    { { "智能体", "agent", "AI agent", "agents", NULL } },
    { { "强化学习", "reinforcement learning", NULL } },
    { { "计算机视觉", "computer vision", NULL } },
    { { "语音识别", "speech recognition", "ASR", NULL } },
    { { "自动驾驶", "autonomous driving", "self-driving", NULL } },
    { { "开源", "open source", "open-source", NULL } },
    { { "芯片", "chip", "chips", "semiconductor", NULL } },
    { { "算力", "compute", "computing power", NULL } },
    { { "数据集", "dataset", "datasets", NULL } },
    { { "生成式", "generative", NULL } },
    { { "幻觉", "hallucination", "hallucinations", NULL } },
};
#define NSYN ((int)(sizeof(SYN) / sizeof(SYN[0])))

static int ci_find(const char *hay, const char *needle) {
    size_t hn = strlen(hay), nn = strlen(needle);
    if (!nn || hn < nn) return -1;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t k = 0;
        while (k < nn && tolower((unsigned char)hay[i + k]) == tolower((unsigned char)needle[k])) k++;
        if (k == nn) return (int)i;
    }
    return -1;
}

/* 生成同义词替换后的查询串。返回变体数。
 * 只在原词出现的位置做一次替换，单组单替换，不递归、不组合爆炸。 */
int syn_variants(const char *q, char out[][512], int maxn) {
    int n = 0;
    for (int g = 0; g < NSYN && n < maxn; g++) {
        for (int a = 0; SYN[g].alts[a] && n < maxn; a++) {
            const char *hit = SYN[g].alts[a];
            int at = ci_find(q, hit);
            if (at < 0) continue;
            for (int b = 0; SYN[g].alts[b] && n < maxn; b++) {
                if (b == a) continue;
                const char *rep = SYN[g].alts[b];
                size_t pre = (size_t)at, post = strlen(q) - pre - strlen(hit);
                if (pre + strlen(rep) + post + 1 >= 512) continue;
                memcpy(out[n], q, pre);
                memcpy(out[n] + pre, rep, strlen(rep));
                memcpy(out[n] + pre + strlen(rep), q + pre + strlen(hit), post + 1);
                /* 和原查询完全一样就丢掉 */
                if (strcmp(out[n], q)) n++;
            }
            break;   /* 一组只处理第一个命中的别名 */
        }
    }
    return n;
}