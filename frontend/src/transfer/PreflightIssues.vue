<script setup lang="ts">
import {computed,ref} from 'vue'
import {origins,severities,kinds,type Report,type Group,type Issue} from './preflightIssues'

const props=defineProps<{report:Report}>()
const severity=ref(''),origin=ref(''),code=ref(''),search=ref(''),message=ref('')
const issues:Record<string,string>={
  DESTINATION_COMPARE_REQUIRED:'同名且大小相同，传输时比较内容',
  DESTINATION_CONTENT_MISMATCH:'同名文件内容不同',
  SOURCE_CHANGED:'比较期间源文件已变化',DESTINATION_CHANGED:'比较期间目标文件已变化',
  SOURCE_HASH_FAILED:'无法读取源文件摘要',DESTINATION_COMPARE_FAILED:'无法比较目标文件',
  CONTENT_CHECK_INCOMPLETE:'内容比较未完成',CONTENT_CHECK_UNSUPPORTED:'对端不支持内容预检',
  DESTINATION_SIZE_MISMATCH:'同名文件大小不同',
  DESTINATION_SIZE_UNKNOWN:'目标文件大小未知，传输时比较内容',
  POSSIBLE_INSUFFICIENT_SPACE:'若有文件需要覆盖，空间可能不足',
  DESTINATION_WILL_SKIP:'将保留已有普通文件',
  DESTINATION_EXISTS:'目标文件已存在',DESTINATION_TYPE_CONFLICT:'目标类型冲突或经过链接',
  SOURCE_MISSING:'源文件缺失',SOURCE_UNREADABLE:'无法读取源项目',SOURCE_DENIED:'无权读取源项目',
  LINK_TARGET_NOT_SELECTED:'链接目标未选中',LINK_CYCLE:'链接成环',LINK_DEPTH_EXCEEDED:'链接层数过多',
  INVALID_BASE_PATH:'基目录不匹配',UNSUPPORTED_LINK:'存在不支持的链接',UNSUPPORTED_PROFILE:'压缩参数不受支持',
  WRITE_ACCESS_UNVERIFIED:'未试写，写入权限仍需在传输时确认',LINK_CREATION_UNVERIFIED:'未尝试创建链接',
  UNSUPPORTED_LINK_RESTORE:'目标未开启链接恢复',INSUFFICIENT_SPACE:'目标可用空间可能不足',
  FALLBACK_SPACE:'链接回退为复制时空间可能不足',SKIPPED_ENTRIES:'有项目会跳过',INSPECTION_LIMIT:'已达检查上限',
  PEER_UNSUPPORTED:'对端不支持预检',DESTINATION_UNCHECKED:'未检查目标端',URL_CONTENT_UNCHECKED:'未读取归档内容',
  DUPLICATE_ARCHIVE_NAME:'归档内名称冲突',OVERLAPPING_SELECTION:'父子项目重复选择',DUPLICATE_SELECTION:'重复选择',
  INVALID_SOURCE:'源路径无效',INVALID_ENTRY:'归档条目无效',UNSUPPORTED_ENTRY:'不支持的条目类型',
  INVALID_ARCHIVE_NAME:'压缩包名称无效',ARCHIVE_SIZE_UNKNOWN:'压缩包大小尚未确定',MANIFEST_INCOMPLETE:'清单不完整',
  DESTINATION_UNAVAILABLE:'目标不可访问',RECLAIM_UNCERTAIN:'无法确认覆盖后是否释放旧文件空间',SPACE_UNKNOWN:'无法读取可用空间',TEMPORARY_SPACE_UNKNOWN:'临时空间需求未知'
}
const advice:Record<string,string>={
  DESTINATION_SIZE_MISMATCH:'内容不同。停止模式下请先处理冲突，条件覆盖模式下将替换原文件。',
  DESTINATION_COMPARE_REQUIRED:'预检不读取文件正文，实际跳过数量以传输回执为准。',
  POSSIBLE_INSUFFICIENT_SPACE:'请按预计写入上限预留空间。',
  DESTINATION_WILL_SKIP:'同名文件的内容可能不同。若需更新，请核实后选择覆盖。',
  DESTINATION_EXISTS:'请核对现有文件。若需保留原文件，请换用空目录。',
  DESTINATION_TYPE_CONFLICT:'请检查冲突位置或选择其他目录。确认覆盖也无法解决类型冲突。',
  LINK_TARGET_NOT_SELECTED:'请将链接目标一并选入归档。',
  UNSUPPORTED_LINK_RESTORE:'请核对目标端的链接恢复设置，或调整保留链接选项。',
  SOURCE_MISSING:'请刷新文件列表，检查源项目是否仍然存在。',
  SOURCE_DENIED:'请检查源项目的访问权限。',
  INSUFFICIENT_SPACE:'请先释放空间或更换目标目录。',
  FALLBACK_SPACE:'请预留链接还原失败时复制文件所需的空间。'
}
const title=(code:string)=>Object.hasOwn(issues,code)?issues[code]:code
const codes=computed(()=>[...new Set(props.report.issueGroups.map(g=>g.code))])
function matches(item:Group|Issue){
  return (!severity.value||severity.value===item.severity)&&(!origin.value||origin.value===item.origin)&&(!code.value||code.value===item.code)
}
const groups=computed(()=>props.report.issueGroups.filter(matches).sort((a,b)=>a.severity.localeCompare(b.severity)||Number(b.count)-Number(a.count)))
const examples=computed(()=>{
  const q=search.value.trim().toLowerCase()
  return props.report.issues.filter(i=>matches(i)&&(!q||i.entry.toLowerCase().includes(q)||i.code.toLowerCase().includes(q)))
    .sort((a,b)=>a.severity.localeCompare(b.severity))
})
function select(group?:Group){
  origin.value=group?.origin??''
  severity.value=group?.severity??''
  code.value=group?.code??''
  search.value=message.value=''
}
function blocked(i:Issue){
  if(i.conflictSegment===undefined)return ''
  return i.entry.split('/').slice(0,i.conflictSegment+1).join('/')
}
async function copy(name:string){
  try{await navigator.clipboard.writeText(name);message.value='已复制相对路径。'}
  catch{message.value='无法访问剪贴板，请选择路径文字手动复制。'}
}
</script>
<template>
  <section aria-label="问题分类" class="breakdown">
    <p v-if="!report.issueGroupsComplete">分类统计不完整，所列数量仅代表已知问题，请以报告总数为准。</p>
    <div class="filters">
      <label>严重程度<select v-model="severity"><option value="">全部</option><option v-for="(label,k) in severities" :key="k" :value="k">{{label}}</option></select></label>
      <label>问题来源<select v-model="origin"><option value="">全部</option><option v-for="(label,k) in origins" :key="k" :value="k">{{label}}</option></select></label>
      <label class="category">问题类型<select v-model="code"><option value="">全部</option><option v-for="c in codes" :key="c" :value="c">{{title(c)}}</option></select></label>
      <button type="button" @click="select()">清除筛选</button>
    </div>
    <ul class="categories" aria-label="按类别统计">
      <li v-for="g in groups" :key="g.code+g.origin+g.severity">
        <div>
          <strong :class="{error:g.severity==='ERROR'}">{{severities[g.severity]}} · {{origins[g.origin]}} · {{title(g.code)}}</strong>
          <span> {{g.count}} 项</span>
          <small v-if="advice[g.code]">{{advice[g.code]}}</small>
        </div>
        <button type="button" :disabled="!+g.retained" @click="select(g)">查看样例 ({{g.retained}})</button>
      </li>
    </ul>
    <p>已保留 {{report.issues.length}} 条样例 · 省略 {{report.omittedIssues}} 条问题 · 已知省略 {{report.omittedPaths}} 条路径</p>
    <label>搜索样例<input type="search" v-model="search" placeholder="相对路径或问题代码"></label>
    <p role="status">匹配 {{examples.length}} 条样例。{{message}}</p>
    <ol v-if="examples.length" tabindex="0" aria-label="问题样例">
      <li v-for="(i,k) in examples" :key="k">
        <div>
          <small>{{severities[i.severity]}} · {{origins[i.origin]}} · {{i.code}}</small>
          <bdi v-if="i.entry" dir="auto">{{i.entry}}</bdi>
          <span v-else>{{i.entryOmitted?'路径已省略':'无条目路径'}}</span>
          <small v-if="i.conflictSegment!==undefined">冲突位置 · <bdi>{{blocked(i)}}</bdi></small>
          <small v-if="i.expected&&i.actual">需要{{kinds[i.expected]}}，实际为{{kinds[i.actual]}}</small>
        </div>
        <button v-if="i.entry" type="button" @click="copy(i.entry)">复制相对路径</button>
      </li>
    </ol>
  </section>
</template>
<style scoped>
.breakdown{border-top:1px solid #c6dff7;padding-top:10px;margin-top:10px;line-height:1.5;min-width:0}
.filters,li{display:flex;flex-wrap:wrap;align-items:end;gap:8px}
label{display:grid;min-width:0;gap:3px;color:#164e80}
.category,li>div{flex:1 1 170px;min-width:0}
select,input,button{min-width:0;max-width:100%;box-sizing:border-box;color:#145591;background:white;border:1px solid #99bde1;border-radius:6px;font:inherit;padding:6px 8px;transition:background .16s}
button{cursor:pointer;align-self:center}
.filters button{align-self:end}
button:enabled:hover{background:#dfedff}
button:disabled{opacity:.6}
:focus-visible{outline:2px solid #146bc2;outline-offset:1px}
ul,ol{list-style:none;margin:8px 0;max-height:18em;overflow:auto;padding:0 10px;background:white;border-radius:8px}
li{padding:8px 2px;align-items:center}
li+li{border-top:1px solid #e0ebf5}
small{display:block;font-size:13px;color:#435f79}
bdi{white-space:pre-wrap;user-select:text}
p{margin:6px 0}
.error{color:#a32b2b}
@media(max-width:520px){.filters{display:grid;grid-template-columns:1fr 1fr}.category{grid-column:1/-1}.filters button{justify-self:start}li{align-items:flex-start;flex-direction:column}li>div{flex:auto;max-width:100%}li button{align-self:start}}
</style>
