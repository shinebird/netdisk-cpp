<script setup lang="ts">
import {bytes} from '../toolApi'
import {finished,type useUploads} from './uploadManager'
import type {Task} from './transfer'
const {uploads}=defineProps<{uploads:ReturnType<typeof useUploads>}>()
const {tasks,summary,step,pause,resume,cancel,clear}=uploads
function select(t:Task) {
  const chooser=document.createElement('input')
  chooser.type='file'
  chooser.onchange=()=>{if(chooser.files?.[0])resume(t,chooser.files[0])}
  chooser.click()
}
const eta=(t:Task)=>{
  const seconds=Math.ceil((t.data.size-t.sent)/t.rate)
  return seconds>60?Math.ceil(seconds/60)+' 分钟':seconds+' 秒'
}
</script>
<template>
<section v-if="tasks.length" class="card uploads" aria-label="上传任务">
  <div class="heading">
    <h2>上传任务 · {{ tasks.length }}</h2>
    <button v-if="tasks.some(t=>finished(t)||(!step&&t.state==='error'))" class="plain" @click="clear">清除已结束</button>
  </div>
  <p role="status">{{ summary }}</p>
  <div class="queue">
    <article v-for="t of tasks" :key="t.data.key" :aria-label="t.data.fileName">
      <div class="caption"><strong>{{ t.data.fileName }}</strong>
        <span :class="{problem:t.state==='error'||t.state==='expired'}" role="status">{{ t.phase }}</span>
      </div>
      <small>{{ t.data.directory }}</small>
      <progress :aria-label="t.data.fileName+' 已发送'" :value="t.state==='done'?1:t.sent/(t.data.size||1)" max="1"/>
      <div class="stats">
        <span>已发送 {{ bytes(t.sent) }} / {{ bytes(t.data.size) }}</span>
        <span v-if="step">已确认 {{ bytes(t.data.offset) }}</span>
        <span v-if="step&&t.data.offset<t.data.size&&t.data.size-t.data.offset<1024">还需确认 {{ t.data.size-t.data.offset }} B</span>
        <span v-if="t.rate&&t.sent<t.data.size">{{ bytes(t.rate) }}/s · 约余 {{ eta(t) }}</span>
      </div>
      <small v-if="t.data.expires&&!finished(t)">会话有效至 {{ new Date(t.data.expires).toLocaleString('zh-CN') }}</small>
      <div v-if="step&&!finished(t)" class="controls">
        <template v-if="t.state==='error'||t.state==='paused'">
          <button v-if="t.file||t.data.sha256" class="primary" @click="resume(t)">{{ t.data.sha256?'核对并提交':'继续' }}</button>
          <button v-if="!t.data.sha256" @click="select(t)">重新选择原文件</button>
        </template>
        <button v-else-if="!t.cancel" @click="pause(t)">暂停</button>
        <button :disabled="t.cancel&&t.state!=='error'" @click="cancel(t)">取消上传</button>
      </div>
    </article>
  </div>
</section>
</template>
<style scoped>
.uploads {margin-bottom:18px;border-top:3px solid #64a5e6}
.heading {margin:0 0 6px}
.queue {max-height:55vh;overflow:auto;margin-top:10px}
article {padding:14px 4px;border-top:1px solid #e1ebf4;overflow-wrap:anywhere}
.caption,.stats,.controls {display:flex;gap:6px 16px;align-items:center;flex-wrap:wrap}
.caption {justify-content:space-between}
.caption span {color:#1268b4}
.caption .problem {color:#963a10}
small,.stats,p {font-size:14px;color:#526f86;font-variant-numeric:tabular-nums}
progress {display:block;height:12px;margin:8px 0}
.controls {margin-top:10px;gap:8px}
</style>
