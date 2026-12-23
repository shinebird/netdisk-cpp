<script setup lang="ts">
import {computed,ref,watch} from 'vue'
import TaskRateEditor from './transfer/TaskRateEditor.vue'
import TaskNameEditor from './transfer/TaskNameEditor.vue'
import TaskBatchActions from './transfer/TaskBatchActions.vue'
import type {ManagementAction} from './transfer/taskApi'
import ReceiptCheck from './transfer/ReceiptCheck.vue'
import {bytes} from './toolApi'
import {useTasks} from './transfer/taskManager'
import {states,kinds,active,matchesSearch,explanation,type Kind,type State,type Task} from './transfer/taskTypes'

const props=defineProps<{kind?:Kind}>()
const {rateControl,saveRate,naming,saveName,batchSize,managing,notice,manageTasks,rows,multi,expired,persistent,selected,focused,loading,live,error,refresh,requestStop,follow}=useTasks(props.kind)
const deltaPhases:Record<string,string>={scanning:'扫描文件',comparing:'比较文件内容',signing:'生成旧文件块签名',matching:'计算文件内部差异',sealing:'确认差异计划',sending:'传输新增数据',rebuilding:'重建目标文件',verifying:'校验归档',publishing:'发布文件'}
const filter=ref<State|''>(''),direction=ref<Kind|''>('')
const controls=computed(()=>!props.kind&&!!batchSize.value&&!expired.value)
const search=ref('')
const scope=ref<'visible'|'hidden'|'all'>('visible')
const checked=ref(new Map<string,string>())
const visible=computed(()=>rows.value.filter(t=>
  (!batchSize.value||scope.value==='all'||!!t.hidden===(scope.value==='hidden'))&&
  matchesSearch(t,search.value)&&
  (!filter.value||filter.value===t.state)&&
  (!direction.value||direction.value===t.kind)))
// Keep an open draft mounted if a remote edit moves it outside the current filter.
const editing=ref(new Set<string>())
function markEditing(instance:string,open:boolean){
  if(open)editing.value.add(instance)
  else editing.value.delete(instance)
}
const display=computed(()=>{
  const matches=new Set(visible.value)
  const cards=props.kind?visible.value.slice(0,5):
    rows.value.filter(t=>matches.has(t)||t.instanceId&&editing.value.has(t.instanceId))
  return cards.map(t=>({...t,matched:matches.has(t),result:t.archivePull?.receipt??t.verifiedHttpsUpload?.receipt??t.archiveReceipt,skipped:(t.archivePull?.receipt??t.verifiedHttpsUpload?.receipt??t.archiveReceipt)?.skipped,links:(t.archivePull?.receipt??t.verifiedHttpsUpload?.receipt??t.archiveReceipt)?.links,receipt:t.verifiedHttpsUpload?.receipt??t.archiveReceipt}))
})
const selectable=computed(()=>visible.value.filter(t=>!!t.instanceId))
const chosen=computed(()=>selectable.value.filter(t=>checked.value.get(t.taskId)===t.instanceId))
watch(selectable,()=>{
  if(checked.value.size!==chosen.value.length)
    checked.value=new Map(chosen.value.map(t=>[t.taskId,t.instanceId!]))
})
watch(expired,()=>checked.value.clear())
function select(all:boolean){
  checked.value=new Map(all?selectable.value.map(t=>[t.taskId,t.instanceId!]):[])
}
function toggle(t:Task){
  if(!t.instanceId)return
  if(checked.value.has(t.taskId))checked.value.delete(t.taskId)
  else checked.value.set(t.taskId,t.instanceId)
}
async function apply(action:ManagementAction,tasks:Task[]){
  if(await manageTasks(action,tasks))for(const t of tasks)checked.value.delete(t.taskId)
}
const date=(ms:number)=>new Date(ms).toLocaleString('zh-CN',{hour12:false})
defineExpose({follow})
</script>

<template>
<section class="tasks" :class="{compact:kind}" aria-label="后台传输任务">
  <div class="heading">
    <h2 v-if="kind">近期任务</h2><h1 v-else>后台任务</h1>
    <small v-if="multi&&!expired" role="status">{{ live?'实时同步中':'定时刷新任务列表' }}</small>
    <button type="button" @click="refresh" :disabled="loading">刷新任务</button>
  </div>
  <div class="filters" v-if="!kind">
    <input type="search" v-model="search" aria-label="搜索任务名称或编号" placeholder="搜索任务名称或编号">
    <select v-if="controls" aria-label="记录范围" v-model="scope">
      <option value="visible">当前任务</option><option value="hidden">已隐藏</option><option value="all">全部记录</option>
    </select>
    <select aria-label="任务类型" v-model="direction"><option value="">全部类型</option>
      <option v-for="(label,key) in kinds" :key="key" :value="key">{{ label }}</option></select>
    <select aria-label="任务状态" v-model="filter"><option value="">全部状态</option>
      <option v-for="(label,key) in states" :key="key" :value="key">{{ label }}</option></select>
    <span>共 {{ visible.length }} 项</span>
  </div>
  <p class="hint" v-if="!kind">离开网页后，服务器会继续传输。结束记录最多保留 24 小时。
    <template v-if="persistent">重启后仍可查询记录，中断的任务不会自动重新执行。</template>
    <template v-else-if="persistent===false">服务器重启后清空记录。</template>
  </p>
  <TaskBatchActions v-if="controls" :items="selectable" :chosen="chosen" :busy="managing"
    @select="select" @apply="apply"/>
  <p v-if="notice" class="hint" role="status">{{ notice }}</p>
  <p v-if="error" role="alert">{{ error }}</p>
  <p v-else-if="!display.length" class="empty">{{ loading?'正在查询…':'暂无匹配的任务' }}</p>
  <article v-for="t in display" :key="t.instanceId||t.taskId+'-'+t.createdAtMs" class="card" :class="{watching:multi?live&&active(t):t.taskId===focused?.taskId}" :aria-label="kinds[t.kind]+' '+t.taskId">
    <div class="line">
      <label v-if="controls&&t.instanceId&&t.matched" class="pick">
        <input type="checkbox" :aria-label="'选择任务 '+t.taskId" :checked="checked.get(t.taskId)===t.instanceId"
          :disabled="managing" @change="toggle(t)"><strong>{{ t.displayName||kinds[t.kind] }}</strong>
      </label>
      <strong v-else>{{ t.displayName||kinds[t.kind] }}</strong>
      <small v-if="t.hidden">已隐藏</small><span class="badge" :class="t.state">{{ states[t.state] }}</span></div>
    <small><template v-if="t.displayName">{{ kinds[t.kind] }} · </template><template v-if="t.restored">重启后恢复的记录 · </template>{{ date(t.createdAtMs) }} · {{ t.taskId.slice(0,8) }}<template v-if="t.peerProtocol"> · {{ t.peerProtocol==='grpc'?'gRPC':t.verifiedHttpsUpload?'HTTPS 校验上传':'HTTPS 兼容上传' }}</template><template v-if="t.archivePull"> · 远端拉取 · {{ t.archivePull.protocol==='grpc'?'gRPC':'HTTPS' }}</template></small>
    <small v-if="!t.matched">此任务已移出筛选结果，仅在编辑期间保留。</small>
    <TaskRateEditor v-if="rateControl&&!expired&&t.instanceId&&t.limitVersion!==undefined&&(t.state==='RUNNING'||t.state==='QUEUED')"
      :task="t" :save="saveRate" :disabled="managing"/>
    <TaskNameEditor v-if="!kind&&naming&&!expired&&t.instanceId&&t.nameVersion!==undefined"
      :task="t" :save="saveName" :disabled="managing" @editing="markEditing(t.instanceId,$event)"/>
    <p v-if="t.progress.currentFile" class="filename">{{ t.progress.currentFile }}</p>
    <progress v-if="active(t)" aria-label="当前文件进度" :max="Number(t.progress.currentFileSize)||1"
       :value="Number(t.progress.currentFileSize)>0?Number(t.progress.currentFileBytes):undefined"></progress>
    <p v-if="t.progressIncomplete" class="hint">进度记录不完整，请以目标目录的实际内容为准。</p>
    <div v-else class="metrics">
      <span>已处理 {{ t.progress.processedFiles }}<template v-if="t.progress.totalFiles!==undefined"> / {{ t.progress.totalFiles }}</template> 个文件</span>
      <span>传输 {{ bytes(Number(t.progress.transferredBytes)) }}</span>
      <span v-if="t.limitBytesPerSecond">任务限速 {{ bytes(t.limitBytesPerSecond) }}/s</span>
      <span v-if="active(t)&&t.effectiveLimitBytesPerSecond&&t.effectiveLimitBytesPerSecond!==t.limitBytesPerSecond">本机上限 {{ bytes(t.effectiveLimitBytesPerSecond) }}/s</span>
      <span v-if="t.rateLimited">正在限速</span>
      <span v-if="t.rate!==undefined&&t.state==='RUNNING'">{{ bytes(t.rate) }}/s</span>
    </div>
    <p v-if="t.deltaPhase&&t.state==='RUNNING'" class="hint">{{ deltaPhases[t.deltaPhase] }}</p>
    <p v-if="t.verifiedHttpsUpload&&t.state==='RUNNING'&&t.progress.totalFiles!==undefined" class="hint">正在等待接收端确认</p>
    <p v-if="explanation(t)" class="reason">{{ explanation(t) }}</p>
    <details><summary>任务详情</summary>
      <dl>
        <dt>任务编号</dt><dd>{{ t.taskId }}</dd>
        <template v-if="t.tlsHelloRecordBytes!==undefined">
          <dt>执行端连接</dt><dd>{{ t.proxyType==='http'?'HTTP 代理':t.proxyType==='socks5'?'SOCKS5 代理':'直连' }}</dd>
          <dt>TLS 握手分段</dt><dd>{{ t.tlsHelloRecordBytes?t.tlsHelloRecordBytes+' 字节':'关闭' }}</dd>
        </template>
        <template v-if="t.startedAtMs"><dt>开始时间</dt><dd>{{ date(t.startedAtMs) }}</dd></template>
        <template v-if="t.finishedAtMs"><dt>结束时间</dt><dd>{{ date(t.finishedAtMs) }}</dd></template>
        <dt v-if="!t.progressIncomplete">{{ t.kind==='BATCH_UPLOAD'?'已读取':'已解包' }}</dt><dd v-if="!t.progressIncomplete">{{ bytes(Number(t.progress.processedBytes)) }}</dd>
        <template v-if="t.progress.receivedFiles!==undefined"><dt>对端接收进度</dt><dd>{{ t.progress.receivedFiles }} 个文件</dd></template>
        <template v-if="t.peerProtocol==='grpc'||t.verifiedHttpsUpload"><dt>同名文件</dt><dd>{{ (t.verifiedHttpsUpload?.confirmed??t.confirmed)?'允许覆盖':'不覆盖' }}</dd></template>
        <template v-if="t.skipExisting">
          <dt>同名文件</dt><dd>{{ t.conflictPolicy==='skip-identical'?'相同跳过，不同停止':t.conflictPolicy==='overwrite-if-different'?'相同跳过，不同覆盖':'保留已有普通文件，未比较内容' }}</dd>
          <template v-if="t.comparedBytes"><dt>已比较</dt><dd>{{ t.comparedBytes }} 字节</dd></template>
          <template v-if="t.result?.created&&t.result.replaced">
            <dt>实际新建</dt><dd>{{ t.result.created.files }} 个文件，{{ t.result.created.bytes }} 字节</dd>
            <dt>实际覆盖</dt><dd>{{ t.result.replaced.files }} 个文件，{{ t.result.replaced.bytes }} 字节</dd>
          </template>
          <template v-if="t.archiveResume">
            <dt>归档恢复会话</dt><dd>{{ t.archiveResume.id }}</dd>
            <template v-if="t.archiveResume.previousTask"><dt>上次任务</dt><dd>{{ t.archiveResume.previousTask }}</dd></template>
            <template v-if="t.archiveResume.retainedFiles"><dt>本次复用检查点</dt><dd>{{ t.archiveResume.retainedFiles }} 个文件，{{ t.archiveResume.retainedBytes }} 字节</dd></template>
            <template v-if="t.archiveResume.canResume"><dt>继续传输</dt><dd>在原传输页面选择保留检查点，使用相同参数和上次任务 ID {{ t.taskId }} 重新预检。</dd></template>
          </template>
          <template v-if="t.result?.incremental">
            <dt>选择总量</dt><dd>{{ t.result.incremental.selected.files }} 个文件，{{ t.result.incremental.selected.bytes }} 字节</dd>
            <dt>复用原文件</dt><dd>{{ t.result.incremental.reused.files }} 个文件，省去 {{ t.result.incremental.reused.bytes }} 字节原始内容</dd>
            <template v-if="t.result.incremental.delta">
              <dt>块级重建</dt><dd>{{ t.result.incremental.delta.patchedFiles }} 个文件，复用 {{ t.result.incremental.delta.reusedBlocks }} 个块</dd>
              <dt>复用旧块</dt><dd>{{ t.result.incremental.delta.reusedBytes }} 字节</dd>
              <dt>差异文件新增内容</dt><dd>{{ t.result.incremental.delta.literalBytes }} 字节</dd>
              <dt>整文件发送</dt><dd>{{ Number(t.result.incremental.transferred.files)-Number(t.result.incremental.delta.patchedFiles) }} 个文件</dd>
              <dt>原始内容节省</dt><dd>{{ ((Number(t.result.incremental.reused.bytes)+Number(t.result.incremental.delta.reusedBytes))*100/Math.max(1,Number(t.result.incremental.selected.bytes))).toFixed(2) }}%</dd>
              <dt>计划读取</dt><dd>源端 {{ t.result.incremental.sourceRead }} 字节，目标端 {{ t.result.incremental.destinationRead }} 字节</dd>
            </template>
            <dt>{{ t.result.incremental.delta?'重建及整文件逻辑总量':'实际打包' }}</dt><dd>{{ t.result.incremental.transferred.files }} 个文件，{{ t.result.incremental.transferred.bytes }} 字节</dd>
            <template v-if="!t.result.incremental.delta"><dt>两端比对读取</dt><dd>各 {{ t.result.incremental.sourceRead }} 字节</dd></template>
          </template>
          <template v-else-if="t.skipped">
            <dt>实际跳过</dt><dd>{{ t.skipped.files }} 个文件，{{ t.skipped.bytes }} 字节（计入归档总量）</dd>
          </template>
          <template v-else-if="t.skipping">
            <dt>已跳过</dt><dd>{{ t.skipping.files }} 个文件，{{ t.skipping.bytes }} 字节（处理中）</dd>
          </template>
        </template>
        <template v-if="t.links">
          <dt>归档内链接</dt><dd>软链接 {{ t.links.symbolic }} 个，硬链接 {{ t.links.hard }} 个</dd>
          <template v-if="t.links.copiedSymbolic!=='0'||t.links.copiedHard!=='0'">
            <dt>已改为副本</dt><dd>软链接 {{ t.links.copiedSymbolic }} 个，硬链接 {{ t.links.copiedHard }} 个，额外写入 {{ t.links.copiedBytes }} 字节</dd>
          </template>
        </template>
        <template v-if="t.archivePull">
          <dt>同名文件</dt><dd>{{ t.archivePull.confirmed?'允许覆盖':'不覆盖' }}</dd>
          <template v-if="t.archivePull.receipt">
            <dt>解包结果</dt><dd>{{ t.archivePull.receipt.fileCount }} 个文件，{{ t.archivePull.receipt.directoryCount }} 个目录</dd>
            <dt>归档字节</dt><dd>{{ t.archivePull.receipt.archiveSize }}</dd>
            <dt>解包字节</dt><dd>{{ t.archivePull.receipt.extractedSize }}</dd>
            <dt>SHA-256</dt><dd>{{ t.archivePull.receipt.sha256 }}</dd>
            <dt>摘要校验</dt><dd>{{ t.archivePull.digestVerified?'与预期一致':'仅计算，未提供预期值' }}</dd>
          </template>
        </template>
        <template v-if="t.receiptId">
          <dt>回执编号</dt><dd>{{ t.receiptId }}</dd>
          <template v-if="t.errorCode==='PUBLICATION_UNCERTAIN'"><dt>核实结果</dt><dd>接收端发布结果不明</dd></template>
          <template v-if="t.receiptRecovered||t.receipt"><dt>回执来源</dt><dd>{{ t.receiptRecovered?'接收端查询核实':'上传响应' }}</dd></template>
        </template>
        <template v-if="t.receipt">
          <dt>归档回执</dt><dd>{{ t.receipt.fileCount }} 个文件，{{ t.receipt.directoryCount }} 个目录</dd>
          <dt>归档字节</dt><dd>{{ t.receipt.archiveSize }}</dd>
          <dt>解包字节</dt><dd>{{ t.receipt.extractedSize }}</dd>
          <dt>SHA-256</dt><dd>{{ t.receipt.sha256 }}</dd>
          <dt>摘要校验</dt><dd>已通过</dd>
        </template>
        <template v-if="t.errorCode"><dt>错误代码</dt><dd>{{ t.errorCode }}</dd></template>
      </dl>
      <ReceiptCheck v-if="t.receiptId" :key="t.receiptId" :task="t" @update="follow"/>
    </details>
    <div class="line actions" v-if="active(t)">
      <small v-if="!expired&&(multi||t.taskId===focused?.taskId)">{{ live?'实时更新':'定时刷新' }}</small>
      <button v-else-if="!expired" @click="selected=t.taskId">查看实时进度</button>
      <button @click="requestStop(t)" :disabled="managing||expired||t.state==='STOPPING'">{{ t.archiveResume?'暂停传输':'停止传输' }}</button>
    </div>
    <div class="line actions" v-else-if="controls&&t.instanceId&&t.state!=='UNCERTAIN'">
      <button :disabled="managing" @click="apply(t.hidden?'show':'hide',[t])">{{ t.hidden?'恢复显示':'隐藏记录' }}</button>
    </div>
  </article>
  <a v-if="kind" href="/user/transferTasks">查看全部后台任务 ›</a>
</section>
</template>

<style scoped>
.filters input[type=search]{min-width:0;max-width:100%;flex:1 1 210px}
.pick{min-width:0}
.tasks{min-width:0;overflow-wrap:anywhere}
.heading,.line,.filters,.metrics{display:flex;align-items:center;flex-wrap:wrap;gap:10px}
.heading,.line{justify-content:space-between}
.hint,.metrics,small,.filters span,.empty{color:#536d84;font-size:14px}
.hint,.filters{margin-bottom:16px}
.empty{padding:28px 12px;text-align:center;border:1px dashed #b8cee3;border-radius:12px}
.card{margin:0 0 14px;border:1px solid #d6e4f0;padding:20px}
.pick{display:flex;align-items:center;gap:8px;min-height:42px;cursor:pointer}
.watching{border-color:#83b8ef}
.badge{background:#edf3f9;border-radius:6px;font-size:14px;padding:3px 10px;color:#475f78}
.RUNNING{color:#0756a1;background:#e2f1ff}
.SUCCEEDED{color:#106044;background:#e2f6ee}
.FAILED,.UNCERTAIN,.reason{color:#9a3b12;background:#fff1e6}
.reason{padding:9px;border-radius:6px;font-size:14px;margin-top:10px}
.filename{margin-top:12px}
progress{width:100%;height:10px;accent-color:#1269bd}
.metrics{margin-top:8px;gap:4px 20px}
.tasks details{margin-top:12px}
.tasks summary{color:#1260a6;cursor:pointer}
.tasks dl{display:grid;grid-template-columns:auto minmax(0,1fr);gap:8px 15px;margin:12px 0 0;font-size:14px}
.tasks dd{margin:0}
.actions{margin-top:12px}
.compact .card{padding:14px}
.compact>a{display:inline-block;padding:10px 0}
@media(min-width:951px){.compact{min-width:0}}
</style>
