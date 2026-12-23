<script setup lang="ts">
import {computed,nextTick,ref,shallowReactive,watch} from 'vue'
import {linkMethods,linkProfiles} from './toolApi'
import ArchiveOptions from './ArchiveOptions.vue'
import {legacy,type Profile} from './toolApi'
import {useUploads} from './upload/uploadManager'
import UploadTasks from './upload/UploadTasks.vue'
import {useDirectory} from './files/directory'
import {archiveDownload} from './files/archiveDownload'
import BatchDownloads from './files/BatchDownloads.vue'
import {useBatchDownloads} from './files/batchDownload'
import {batchLinks,fileDownload} from './files/fileDownload'
import {useBrowserDownload} from './files/browserDownload'
import {useFilePreview} from './files/filePreview'
import {explain,FileError} from './files/fileApi'
import {getFileInfo} from './files/fileList'
import {linkLabel,special,useSelectionLinks} from './files/fileLinks'
import {usePreflight} from './transfer/preflight'
import IntegrityPanel from './integrity/IntegrityPanel.vue'
import type {IntegritySupport} from './integrity/integrityApi'
import PreflightResult from './transfer/PreflightResult.vue'
import {archivePreview,archiveSelection} from './transfer/archiveSelection'
import {archiveConflict,containing,useFileSearch} from './files/fileSearch'
import {date,drive,size,title,useFileTable} from './files/fileTable'

const emit=defineEmits<{tasks:[supported:boolean]}>()
const profiles=ref<Profile[]>(legacy),batch=ref(true)
const archive=ref<{method:string;level:number;codec?:string}>({method:'zip',level:9})
const large=ref<HTMLDialogElement>(),input=ref<HTMLInputElement>(),grid=ref<HTMLElement>()
const showLarge=ref(false),copyStatus=ref('')
const searchEnabled=ref(false),archiveTree=ref(false),keepTree=ref(true)
const preserveLinks=ref(false),methods=ref<string[]>([])
const linked=computed(()=>linkProfiles(profiles.value,methods.value))
const integrity=ref<IntegritySupport>()
const check=usePreflight(),preflight=ref(false)
const archives=ref(false),files=ref(false),previews=ref(false)
const uploads=useUploads(dir=>directory.refresh(dir))
const {error:uploadError,ready,step}=uploads
const {preparing,status,failure,download,cancelPreparation,reset}=useBrowserDownload(uploads.signal)
const linksEnabled=ref(false),links=useBatchDownloads(uploads.signal)
defineExpose({busy:computed(()=>uploads.busy.value||!!preparing.value||!!links.busy.value)})
const directory=useDirectory(uploads.signal,caps=>{
  emit('tasks',caps?.transferTasks===true)
  const search=caps?.fileSearch
  searchEnabled.value=search?.version===1&&search.maxResults>=1000&&search.maxDepth>=32&&search.maxScanned===1000000
  linksEnabled.value=caps?.batchDownloadLinks===true
  integrity.value=caps?.integrityVerification
  check.configure(caps?.archivePreflight)
  preflight.value=caps?.archivePreflight?.version===1&&caps.archivePreflight.source
  archives.value=caps?.browserArchiveDownload===true
  methods.value=archives.value?linkMethods(caps?.archiveLinks):[]
  if(!methods.value.length)preserveLinks.value=false
  const tree=caps?.archiveTree
  archiveTree.value=archives.value&&tree?.version===1&&tree.maxSelections>=1000&&tree.maxRequestBytes>=1024*1024
  files.value=caps?.browserFileDownload===true
  previews.value=caps?.browserFilePreview===true
  if(caps){profiles.value=caps.download;batch.value=caps.batchDownloadArchive}
  void uploads.initialize(caps)
})
const {path,target,requested,entries,preview,loading,loaded,received,error,cancelled,
  list,cancel,parent,canInspect,inspectLinks,canShowLinks,canCompare:supportsComparison}=directory
const {name,kind,sensitive,recursive,searching,message,warning,results,available,filtering,shown,search,stop,clear,update}=
  useFileSearch(path,entries,loading,searchEnabled,uploads.signal,inspectLinks)
const {sort,desc,checks,selected,first,page,pages,visible,allChecked,choose,togglePage,locate}=useFileTable(shown,entries)
const canKeepTree=computed(()=>archiveTree.value&&!!results.value&&!searching.value)
watch(canKeepTree,()=>{keepTree.value=true})
const archiveBase=computed(()=>canKeepTree.value&&keepTree.value?path.value:undefined)
const previewNames=computed(()=>archiveBase.value?archivePreview(selected.values(),archiveBase.value):[])
const hasDirectory=computed(()=>[...selected.values()].some(item=>item.isDirectory))
const busy=computed(()=>loading.value||searching.value)
const {canCompare,comparison,comparing,compare,suggestion,conflict:linkConflict}=useSelectionLinks(
  selected,computed(()=>results.value??entries.value),busy,preserveLinks,supportsComparison,uploads.signal)
const conflict=computed(()=>linkConflict.value||(results.value?archiveConflict(selected,!!archiveBase.value):''))
function switchLinks(event:Event){
  const el=event.target as HTMLInputElement
  const requested=el.checked
  el.checked=inspectLinks.value
  void list(path.value,requested)
}
const missing=ref(false)
watch(loading,()=>{missing.value=false})
async function reveal(file:string){
  const dir=containing(file)
  await list(dir)
  if(loading.value||path.value!==dir||error.value||cancelled.value)return
  missing.value=!locate(file)
  await nextTick()
  grid.value?.querySelector<HTMLElement>('.chosen .name button')?.focus()
}
const rows=computed(()=>loading.value?preview.value:visible.value)
const inspecting=ref(false),infoError=ref(''),updated=ref(false)
const unavailable=shallowReactive(new Set<string>())
const stale=computed(()=>[...selected.keys()].some(path=>unavailable.has(path)))
const iconPath=computed(()=>!busy.value&&!stale.value&&first.value&&!special(first.value)?first.value.absolutePath:'')
const icon=useFilePreview(uploads.signal,iconPath,previews)
const enlarged=useFilePreview(uploads.signal,computed(()=>showLarge.value?iconPath.value:''),previews,true)
let inspectRequest:AbortController|undefined
watch(()=>entries.value,()=>unavailable.clear())
watch([()=>first.value?.absolutePath,loading],()=>{
  inspectRequest?.abort()
  inspectRequest=undefined
  inspecting.value=false
  infoError.value=''
  updated.value=false
  showLarge.value=false
},{flush:'sync'})
async function inspect(){
  const entry=first.value
  if(!entry||loading.value||inspecting.value||!canInspect.value)return
  const request=inspectRequest=new AbortController()
  const signal=AbortSignal.any([request.signal,uploads.signal])
  inspecting.value=true
  infoError.value=''
  updated.value=false
  try{
    const info=await getFileInfo(entry.absolutePath,signal,inspectLinks.value)
    if(signal.aborted)return
    if(!update(entry,info))return
    selected.set(info.absolutePath,info)
    unavailable.delete(info.absolutePath)
    updated.value=true
  }catch(e){
    if(signal.aborted)return
    if(e instanceof FileError&&(e.status===403||e.status===404))unavailable.add(entry.absolutePath)
    infoError.value=explain(e)
  }finally{
    if(inspectRequest===request){
      inspecting.value=false
      inspectRequest=undefined
    }
  }
}

watch([()=>first.value?.absolutePath,preserveLinks,busy],()=>{
  if(!busy.value&&preserveLinks.value&&first.value?.linkInfo?.kind==='SYMBOLIC_LINK')void inspect()
})

async function go(n:number){
  if(!Number.isInteger(n)||n<1||n>pages.value)return
  page.value=n
  await nextTick()
  grid.value?.focus({preventScroll:true})
  grid.value?.scrollIntoView({block:'start'})
}
// Preview and progress updates must not overwrite an unsubmitted page number.
const pageInput=ref<number|string>(page.value)
watch(page,n=>{pageInput.value=n})
function jump(){
  void go(Number(pageInput.value))
  pageInput.value=page.value
}
async function exportLinks(path:string){
  if(!linksEnabled.value)return download(batchLinks(path))
  void links.run('create',path)
  await nextTick()
  document.getElementById('batch-links')?.scrollIntoView({block:'nearest'})
}
function inspectSelection(){
  const selection={...archiveSelection([...selected.keys()],archiveBase.value),...archive.value,...(preserveLinks.value?{preserveLinks:true}:{})}
  void check.inspect('source',{selection})
}
function downloadSelection(){
  check.reset()
  if(!busy.value&&!stale.value&&selected.size&&!conflict.value)
    void download(archiveDownload([...selected.keys()],!!first.value?.isDirectory,archive.value,archives.value,archiveBase.value,preserveLinks.value))
}
watch([()=>[...selected.keys()],archive,archiveBase,preserveLinks,loading,stale],()=>{
  copyStatus.value=''
  check.reset()
  links.cancel()
  reset()
})
async function copyPaths(){
  const paths=[...selected.keys()].join('\n')
  try{
    await navigator.clipboard.writeText(paths)
    if(paths===[...selected.keys()].join('\n'))copyStatus.value='路径已复制'
  }catch{copyStatus.value='无法复制，请检查剪贴板权限'}
}
function upload(event:Event){
  const el=event.target as HTMLInputElement
  if(!loading.value)uploads.enqueue(Array.from(el.files||[]),path.value)
  el.value=''
}
</script>
<template>
<div class="heading"><h1>文件管理</h1>
  <button class="primary" :disabled="loading||path==='root'||!ready" @click="input?.click()">上传文件</button>
  <input ref="input" type="file" hidden multiple @change="upload">
</div>
<p v-if="uploadError" role="alert">{{ uploadError }}</p>
<label class="upload-slots">同时上传文件数
  <select v-model.number="uploads.jobs.value" aria-label="同时上传文件数">
    <option v-for="n in 4" :key="n" :value="n">{{ n }}</option>
  </select>
</label>
<UploadTasks :uploads="uploads"/>
<section class="card">
  <form class="pathbar" @submit.prevent="list(target.trim()||'root')">
    <button type="button" :disabled="path==='root'" @click="parent">上一级</button>
    <label class="grow"><span class="sr">目录路径</span><input v-model="target" placeholder="输入目录路径"></label>
    <button>转到</button>
  </form>
  <div class="toolbar">
    <div><button class="plain" @click="list('root')">根目录</button><span v-if="path!=='root'" class="crumb"> / {{ path }}</span></div>
    <details><summary>列表设置</summary><div class="options">
      <label>排序方式<select v-model="sort">
        <option value="byName">名称</option><option value="byDate">修改时间</option>
        <option value="bySize">大小</option><option value="byExt">扩展名</option>
      </select></label>
      <label><input type="checkbox" v-model="desc"> 降序</label>
      <label><input type="checkbox" v-model="checks"> 显示复选框</label>
      <label v-if="canShowLinks"><input type="checkbox" :checked="inspectLinks" :disabled="busy" @change="switchLinks"> 显示链接信息</label>
      <label v-if="linked.length"><input type="checkbox" v-model="preserveLinks"> 打包下载时保留文件软链接和硬链接</label>
      <small v-if="preserveLinks">请选择链接及其目标。仅支持 tar 系列，解包工具需要支持链接。</small>
      <ArchiveOptions :profiles="preserveLinks?linked:profiles" :storage-key="preserveLinks?'downloadProfileLinks':'downloadProfile'" @change="archive=$event"/>
    </div></details>
  </div>
  <form v-if="loaded&&!loading" class="searchbar" role="search" @submit.prevent="search" @keydown.esc.prevent="clear">
    <label class="grow"><span class="sr">搜索名称</span>
      <input v-model="name" type="search" placeholder="筛选当前目录的文件名和目录名" autocomplete="off">
    </label>
    <label><span class="sr">搜索类型</span><select v-model="kind">
      <option v-if="inspectLinks" value="symlink">软链接</option>
      <option v-if="inspectLinks" value="hardlinked">具有硬链接的文件</option>
      <option value="all">全部类型</option><option value="file">文件</option><option value="directory">目录</option>
    </select></label>
    <label><input v-model="sensitive" type="checkbox"> 区分大小写</label>
    <label v-if="available"><input v-model="recursive" type="checkbox"> 包含子目录</label>
    <button v-if="searching" type="button" @click="stop">停止搜索</button>
    <button v-else-if="available&&recursive" class="primary" :disabled="!name">搜索</button>
    <button v-if="filtering||recursive||sensitive" type="button" @click="clear">清除筛选</button>
  </form>
  <div v-if="!loading&&(message||filtering||recursive)" class="notice" role="status">
    <span>{{ message||(recursive?'当前仅筛选本目录，输入关键词后按回车或点击搜索以包含子目录。':'当前目录匹配 '+shown.length+' 项') }}</span>
  </div>
  <div v-if="warning" role="alert" class="notice">{{ warning }}</div>
  <div v-if="missing" role="alert" class="notice">已打开所在目录，未找到该项目。</div>
  <div v-if="loading" class="notice">
    <span role="status">正在读取 {{ requested==='root'?'根目录':requested }} · 已读取 {{ received }} 项</span>
    <button @click="cancel">取消读取</button>
  </div>
  <div v-else-if="error" class="notice" role="alert">
    <span>{{ requested }} · {{ error }}{{ loaded?'，仍显示上次的目录':'' }}</span>
    <button @click="list(requested)">重试</button>
  </div>
  <div v-else-if="cancelled" class="notice">
    <span role="status">已取消读取{{ loaded?'，仍显示上次的目录':'' }}</span>
    <button @click="list(requested)">重新读取</button>
  </div>
  <p v-if="ready&&!loading&&path!=='root'" class="upload-tip">{{ step?'单个或多个文件可断点续传，刷新后需重新选择原文件。':'普通上传不支持断点续传。' }}文件夹请使用<a href="/user/batchUploadFiles">批量上传</a>。</p>
  <div v-if="!busy&&loaded&&shown.length" class="list-controls">
    <div class="group">
      <button @click="togglePage">{{ allChecked?'取消本页选择':'全选本页' }}</button>
      <a v-if="selected.size" href="#selection">已选 {{ selected.size }} 项</a>
      <button v-if="selected.size" class="plain" @click="selected.clear()">清除全部</button>
    </div>
    <div v-if="pages>1" class="group">
      <button :disabled="page===1" @click="go(page-1)">上一页</button>
      <label>第 <input type="number" aria-label="页码" v-model.number="pageInput" min="1" :max="pages"
        @change="jump" @keydown.enter.prevent="jump"> / {{ pages }} 页</label>
      <button :disabled="page===pages" @click="go(page+1)">下一页</button>
    </div>
  </div>
  <div ref="grid" tabindex="-1" class="filegrid" role="group" :aria-busy="busy"
    :aria-label="busy?'目录预览':'文件列表，第 '+page+' 页'">
    <div class="fileline columns"><span>名称</span><span>大小</span><span>修改时间</span></div>
    <div v-for="e in rows" :key="e.absolutePath" class="fileline" :class="{chosen:!busy&&selected.has(e.absolutePath)}">
      <div class="name">
        <input v-if="checks" type="checkbox" :aria-label="'选择 '+title(e)" :disabled="busy"
          :checked="!busy&&selected.has(e.absolutePath)" @change="choose(e,true)">
        <button v-else-if="e.isDirectory||drive(e)" class="plain" :disabled="busy"
          :aria-label="'选择 '+title(e)" @click="choose(e,true)">选择</button>
        <span class="fileglyph" :class="{folder:e.isDirectory||drive(e)}" aria-hidden="true"></span>
        <button class="plain" :disabled="busy" @click="e.isDirectory||drive(e)?list(e.absolutePath):choose(e)"
          :title="title(e)">{{ title(e) }}</button>
        <small v-if="linkLabel(e)" class="link-label">{{ linkLabel(e) }}</small>
      </div>
      <span>{{ size(e) }}</span><time>{{ date(e) }}</time>
      <button v-if="results" class="plain location" :disabled="busy" @click="reveal(e.absolutePath)">
        打开所在目录 · {{ containing(e.absolutePath) }}
      </button>
    </div>
  </div>
  <template v-if="!busy&&loaded">
    <p v-if="!shown.length&&!error&&!cancelled" role="status">{{ filtering?'没有匹配的项目':'目录为空' }}</p>
    <footer class="list-controls">
      <span role="status">{{ shown.length }} 个项目{{ pages>1?' · 第 '+page+' / '+pages+' 页':'' }}</span>
      <div v-if="pages>1" class="group">
        <button :disabled="page===1" @click="go(page-1)">上一页</button>
        <button :disabled="page===pages" @click="go(page+1)">下一页</button>
      </div>
    </footer>
  </template>
</section>
<section v-if="!loading&&selected.size" id="selection" class="card selection" tabindex="-1">
  <div class="heading"><h2>{{ first?title(first):'已选 '+selected.size+' 项' }}</h2>
    <button @click="selected.clear()">清除选择</button>
  </div>
  <template v-if="first">
    <p>{{ first.absolutePath }}</p>
    <p>{{ linkLabel(first)||(first.isDirectory?'目录':first.isRegularFile===false?'其他类型':first.isRegularFile||first.linkInfo?'普通文件':'文件') }}
      · 大小 {{ size(first) }}<template v-if="first.fileSize!==null&&!first.isDirectory">（{{ first.fileSize.toLocaleString('zh-CN') }} 字节）</template>
      · 修改时间 {{ date(first) }}</p>
    <p v-if="first.linkInfo?.kind==='SYMBOLIC_LINK'">链接目标 · {{ first.linkInfo.target||(first.isRegularFile===undefined?'刷新属性后查看':'未提供可显示的相对路径') }}</p>
    <p v-if="first.linkInfo?.hardLinkCount">硬链接数 · {{ first.linkInfo.hardLinkCount }}（包括其他目录中的名称）</p>
    <div v-if="canInspect" class="group">
      <button @click="inspect" :disabled="inspecting">{{ inspecting?'正在读取属性…':'刷新属性' }}</button>
      <span v-if="updated" role="status">属性已更新</span>
    </div>
    <p v-if="infoError" role="alert">{{ infoError }}</p>
    <button v-if="!stale&&!special(first)" class="preview" aria-label="放大预览" @click="showLarge=true;large?.showModal()">
      <img v-if="icon.src.value" :src="icon.src.value" alt="文件预览">
      <span v-else>{{ icon.loading.value?'正在加载预览…':icon.error.value }}</span>
    </button>
  </template>
  <div v-if="suggestion&&!stale" class="archive-layout">
    <p>{{ suggestion.link.fileName }} 指向 {{ suggestion.entry.fileName }}，打包时请同时包含目标。</p>
    <button @click="choose(suggestion.entry,true)">同时选择目标</button>
  </div>
  <div v-else-if="preserveLinks&&first?.linkInfo?.kind==='SYMBOLIC_LINK'&&!stale" class="notice">
    请检查目标和中间链接是否都在打包范围内。仅保留指向归档内普通文件的相对软链接。
  </div>
  <div v-if="canKeepTree&&!stale" class="archive-layout">
    <label><input v-model="keepTree" type="checkbox">保留目录结构</label>
    <p v-if="keepTree">归档内的路径从 {{ path }} 开始计算。</p>
    <p v-else>已选项目将直接放在压缩包顶层。</p>
    <p v-if="hasDirectory">选中的目录会包含其全部可归档内容，包括未匹配搜索条件的文件。</p>
    <div v-if="previewNames.length">
      <strong>归档路径预览</strong>
      <ul><li v-for="item in previewNames" :key="item">{{ item }}</li></ul>
      <span v-if="selected.size>previewNames.length">另有 {{ selected.size-previewNames.length }} 项</span>
    </div>
  </div>
  <div v-if="stale" class="notice">
    <span>所选项目已不可用，请刷新目录或取消选择。</span>
    <button @click="list(path)">刷新目录</button>
  </div>
  <div v-else class="actions">
    <button @click="copyPaths">复制路径</button>
    <button v-if="canCompare" :disabled="comparing" @click="compare">{{ comparing?'正在比较…':'比较文件身份' }}</button>
    <button v-if="first&&!special(first)" :disabled="!!preparing" @click="download(fileDownload(first.absolutePath,files))">
      {{ preparing==='file'?'正在准备下载…':'下载' }}
    </button>
    <button v-if="first?.isDirectory" :disabled="!!preparing||!!links.busy.value" @click="exportLinks(first.absolutePath)">获取批量下载链接</button>
    <button v-if="preflight&&archives" :disabled="!!preparing||!!conflict||check.running.value" @click="inspectSelection">归档预检</button>
    <button v-if="archives||batch||first?.isDirectory" :disabled="!!preparing||!!conflict" @click="downloadSelection">
      {{ preparing==='archive'?'正在准备压缩包…':'下载压缩包' }}
    </button>
    <button v-if="preparing" @click="cancelPreparation">取消准备</button>
  </div>
  <IntegrityPanel v-if="first&&!stale" :key="first.absolutePath" :support="integrity" :source="first.absolutePath" :folder="first.isDirectory"/>
  <PreflightResult :check="check" :disabled="!!preparing||!!conflict||!preflight||!archives" @retry="inspectSelection"/>
  <p v-if="comparison" role="status">{{ comparison }}</p>
  <p v-if="conflict" role="alert">{{ conflict }}</p>
  <p v-if="first?.isDirectory&&!linksEnabled" class="upload-tip">旧版批量下载链接含登录信息，请勿分享。</p>
  <p v-if="status" role="status">{{ status }}</p>
  <p v-if="failure" role="alert">{{ failure }}</p>
  <span role="status">{{ copyStatus }}</span>
  <dialog ref="large" @close="showLarge=false">
    <img v-if="enlarged.src.value" :src="enlarged.src.value" alt="大图预览">
    <p v-else role="status">{{ enlarged.loading.value?'正在加载大图…':enlarged.error.value }}</p>
    <button @click="large?.close()">关闭</button>
  </dialog>
</section>
<BatchDownloads v-if="linksEnabled" id="batch-links" :tasks="links"/>
</template>

<style scoped>
.searchbar {display:flex;gap:10px;align-items:center;flex-wrap:wrap;margin:0 0 12px;font-size:14px}
.searchbar .grow {flex:1 1 214px}
.searchbar label {white-space:nowrap}
.searchbar input[type=checkbox] {vertical-align:middle}
.fileline .location {grid-column:1/-1;text-align:left;overflow-wrap:anywhere;min-height:30px;font-size:13px;justify-self:start}
.upload-tip {color:#526f86;font-size:14px;margin:0 0 12px}
.notice,.list-controls,.group {display:flex;align-items:center;gap:8px;flex-wrap:wrap}
.notice,.list-controls {justify-content:space-between;margin-bottom:12px;font-size:14px}
.notice {background:#eff6ff;padding:8px 12px;border-radius:8px;color:#155c99}
.notice span,.selection h2,.toolbar>div {overflow-wrap:anywhere;min-width:0}
.notice[role=alert] {background:#fff2ec;color:#8f370d}
.archive-layout {margin:12px 0;padding:10px 14px;border-radius:8px;background:#eff6ff;color:#155c99;font-size:14px;overflow-wrap:anywhere}
.archive-layout label {display:inline-flex;align-items:center;gap:6px;min-height:32px;cursor:pointer;font-weight:600}
.archive-layout label:hover {color:#083e79}
.archive-layout input:focus-visible {outline:2px solid #1267b3;outline-offset:3px}
.archive-layout p,.archive-layout ul {margin:6px 0}
.archive-layout ul {padding-left:20px;max-height:12em;overflow:auto}
.link-label {border:1px solid #bad8f5;border-radius:5px;padding:2px 6px;color:#125b96;background:#eff6ff;font-size:12px;flex-shrink:0}
.selection .heading button {flex-shrink:0}
.selection .group {margin-bottom:12px;font-size:14px;color:#155c99}
.list-controls button,.list-controls input {padding:6px 10px}
.list-controls input {width:5.5em}
.filegrid {scroll-margin-top:12px}
.fileline:not(.columns):hover {background:#f4f9ff}
.fileline.chosen:hover {background:#e2f0ff}
@media(max-width:660px){
  .group {gap:6px}
  .name:has(.link-label) {flex-wrap:wrap;gap:6px}
  .name:has(.link-label) button {max-width:calc(100% - 52px)}
  .list-controls input {width:4em}
  .list-controls button,.list-controls input {padding:6px}
  .fileline>span {overflow-wrap:anywhere}
}
</style>

<style scoped>
.upload-slots{display:inline-flex;align-items:center;gap:.6rem;margin:.6rem 0;color:#275486}
.upload-slots select{font:inherit;color:#174d86;background:white;border:1px solid #b6cfea;border-radius:.45rem;padding:.4rem .7rem}
.upload-slots select:focus-visible{outline:2px solid #2673cf}
</style>
