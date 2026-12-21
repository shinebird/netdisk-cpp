<script setup lang="ts">
import type {useBatchDownloads} from './batchDownload'
import {bytes} from '../toolApi'

const props=defineProps<{tasks:ReturnType<typeof useBatchDownloads>}>()
const {entries,busy,message,error,latest,visible,run,cancel,save}=props.tasks
</script>

<template>
<section class="card batches" aria-label="批量下载链接">
  <div class="heading">
    <h2>批量下载链接</h2>
    <button :disabled="!!busy" @click="run('list')">{{ visible?'刷新任务':'查看有效任务' }}</button>
  </div>
  <template v-if="visible">
    <div v-if="busy==='create'" class="actions">
      <span role="status">正在读取目录及文件信息…</span>
      <button @click="cancel">取消生成</button>
    </div>
    <p v-else-if="busy" role="status">正在更新任务…</p>
    <p v-if="error" role="alert">{{ error }}</p>
    <p v-if="message" role="status">{{ message }}</p>
    <p v-if="!entries.length&&!busy&&!error&&!message">当前没有有效任务</p>
    <p v-if="entries.length" class="tip">请妥善保管链接文件。将文本导入下载工具，全部下载到同一空目录后，检查并运行 move_path.ps1 恢复目录结构。登录失效后不能发起新请求。</p>
    <article v-for="b in entries" :key="b.batchId">
      <strong>{{ b.path }}</strong>
      <p>{{ b.fileCount }} 个文件 · {{ b.directoryCount }} 个目录 · {{ bytes(Number(b.totalBytes)) }}</p>
      <p>到期时间 {{ new Date(b.expiresAtMs).toLocaleString() }} · 编号 {{ b.batchId.slice(0,8) }}</p>
      <div class="actions">
        <button v-if="latest===b.batchId" class="primary" @click="save">保存链接文件</button>
        <button :disabled="!!busy" @click="run('revoke',b.batchId)">撤销链接</button>
      </div>
    </article>
  </template>
</section>
</template>

<style scoped>
.batches {margin-top:16px;overflow-wrap:anywhere}
.heading {margin-bottom:0;flex-wrap:wrap}
article {margin-top:14px;border-top:1px solid #d8e4ed;padding-top:14px}
p {margin-top:6px;color:#42627c;font-size:14px}
.tip {background:#eff6ff;padding:10px 12px;border-radius:8px;color:#155c99}
p[role=alert] {color:#8f370d}
</style>
