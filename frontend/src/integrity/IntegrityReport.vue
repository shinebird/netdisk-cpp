<script setup lang="ts">
import {computed,ref} from 'vue'
import {bytes} from '../toolApi'
import type {Report} from './integrityApi'

const props=defineProps<{report:Report}>()
const titles={MATCH:'核验一致',DIFFERENT:'发现差异',INCOMPLETE:'核验不完整'}
const labels:Record<string,string>={
  MISSING:'目标缺失',EXTRA:'目标多余',TYPE_MISMATCH:'类型不同',SIZE_MISMATCH:'长度不同',CONTENT_MISMATCH:'内容不同',
  HARDLINK_SPLIT:'硬链接已拆分',HARDLINK_MERGED:'独立文件已合并',SYMLINK_TARGET_MISMATCH:'软链接目标不同',
  BROKEN_LINK:'断开的链接',LINK_CYCLE:'循环链接',UNSUPPORTED_ENTRY:'不支持的条目或链接',EXPECTED_FILE:'需要普通文件',
  SOURCE_UNREADABLE:'源端读取失败',DESTINATION_UNREADABLE:'目标端读取失败',SOURCE_CHANGED:'源端已变化',
  DESTINATION_CHANGED:'目标端已变化',DIRECTORY_CHANGED:'目录已变化',PEER_UNAVAILABLE:'无法完成对端核验',
  MEMORY_LIMIT:'超出内存预算',DEPTH_LIMIT:'超出目录深度',ENTRY_LIMIT:'超出条目上限'
}
const filter=ref('')
const codes=computed(()=>Array.from(new Set(props.report.issues.map(i=>i.code))))
const visible=computed(()=>props.report.issues.filter(i=>!filter.value||i.code===filter.value))
function save(){
  const url=URL.createObjectURL(new Blob([JSON.stringify(props.report,null,2)],{type:'application/json'}))
  const a=document.createElement('a')
  a.href=url
  a.download='netdisk-integrity.json'
  a.click()
  setTimeout(()=>URL.revokeObjectURL(url),30000)
}
</script>

<template>
<section class="summary" aria-label="核验报告">
  <h3 role="status">{{ titles[report.result] }} · {{ report.differences }} 项差异，{{ report.errors }} 项无法核验</h3>
  <p>内容一致 {{ report.matchedFiles }} · 缺失文件 {{ report.missingFiles }} · 多余文件 {{ report.extraFiles }}</p>
  <p>长度不同 {{ report.sizeMismatches }} · 内容不同 {{ report.contentMismatches }} · 类型不同 {{ report.typeMismatches }} · 链接变化 {{ report.linkMismatches }}</p>
  <p>源端读取 {{ bytes(Number(report.sourceHashedBytes)) }} · 目标端读取 {{ bytes(Number(report.destinationHashedBytes)) }} · 提醒 {{ report.warnings }}</p>
  <p v-if="report.actualSha256">实际 SHA-256 <code>{{ report.actualSha256 }}</code></p>
  <label v-if="codes.length">筛选明细
    <select v-model="filter"><option value="">全部</option><option v-for="code in codes" :key="code" :value="code">{{ labels[code]||code }}</option></select>
  </label>
  <p v-if="report.truncated">仅显示部分明细，统计已包含全部已发现的问题。</p>
  <ul v-if="visible.length">
    <li v-for="(issue,i) in visible" :key="i">{{ issue.severity==='warning'?'提醒 · ':'' }}{{ labels[issue.code]||issue.code }} · <bdi>{{ issue.path||'根路径' }}</bdi></li>
  </ul>
  <button type="button" @click="save">导出 JSON 报告</button>
</section>
</template>

<style scoped>
.summary{margin-top:16px;padding:14px;background:#f3f8ff;border-radius:10px;overflow-wrap:anywhere}
h3,p{margin:0 0 9px}
ul{max-height:16rem;overflow:auto;padding-left:1.4em}
</style>
