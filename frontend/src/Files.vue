<script setup lang="ts">
import {computed,nextTick,ref,shallowReactive,triggerRef,watch} from 'vue'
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
import {date,drive,size,title,useFileTable} from './files/fileTable'

const emit=defineEmits<{tasks:[supported:boolean]}>()
const profiles=ref<Profile[]>(legacy),batch=ref(true)
const archive=ref<{method:string;level:number;codec?:string}>({method:'zip',level:9})
const large=ref<HTMLDialogElement>(),input=ref<HTMLInputElement>(),grid=ref<HTMLElement>()
const showLarge=ref(false),copyStatus=ref('')
const archives=ref(false),files=ref(false),previews=ref(false)
const uploads=useUploads(dir=>directory.refresh(dir))
const {error:uploadError,ready,step}=uploads
const {preparing,status,failure,download,cancelPreparation,reset}=useBrowserDownload(uploads.signal)
const linksEnabled=ref(false),links=useBatchDownloads(uploads.signal)
defineExpose({busy:computed(()=>uploads.busy.value||!!preparing.value||!!links.busy.value)})
const directory=useDirectory(uploads.signal,caps=>{
  emit('tasks',caps?.transferTasks===true)
  linksEnabled.value=caps?.batchDownloadLinks===true
  archives.value=caps?.browserArchiveDownload===true
  files.value=caps?.browserFileDownload===true
  previews.value=caps?.browserFilePreview===true
  if(caps){profiles.value=caps.download;batch.value=caps.batchDownloadArchive}
  void uploads.initialize(caps)
})
const {path,target,requested,entries,preview,loading,loaded,received,error,cancelled,
  list,cancel,parent,canInspect}=directory
const {sort,desc,checks,selected,first,page,pages,visible,allChecked,choose,togglePage}=useFileTable(entries)
const rows=computed(()=>loading.value?preview.value:visible.value)
const inspecting=ref(false),infoError=ref(''),updated=ref(false)
const unavailable=shallowReactive(new Set<string>())
const stale=computed(()=>[...selected.keys()].some(path=>unavailable.has(path)))
const iconPath=computed(()=>!loading.value&&!stale.value?first.value?.absolutePath||'':'')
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
    const info=await getFileInfo(entry.absolutePath,signal)
    if(signal.aborted)return
    const index=entries.value.indexOf(entry)
    if(index<0)return
    entries.value[index]=info
    triggerRef(entries)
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

async function go(n:number){
  if(!Number.isInteger(n)||n<1||n>pages.value)return
  page.value=n
  await nextTick()
  grid.value?.focus({preventScroll:true})
  grid.value?.scrollIntoView({block:'start'})
}
function jump(event:Event){
  const field=event.target as HTMLInputElement
  void go(field.valueAsNumber)
  field.value=String(page.value)
}
async function exportLinks(path:string){
  if(!linksEnabled.value)return download(batchLinks(path))
  void links.run('create',path)
  await nextTick()
  document.getElementById('batch-links')?.scrollIntoView({block:'nearest'})
}
function downloadSelection(){
  if(!loading.value&&!stale.value&&selected.size)
    void download(archiveDownload([...selected.keys()],!!first.value?.isDirectory,archive.value,archives.value))
}
watch([()=>[...selected.keys()],archive,loading,stale],()=>{
  copyStatus.value=''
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
      <ArchiveOptions :profiles="profiles" storage-key="downloadProfile" @change="archive=$event"/>
    </div></details>
  </div>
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
  <div v-if="!loading&&loaded&&entries.length" class="list-controls">
    <div class="group">
      <button @click="togglePage">{{ allChecked?'取消本页选择':'全选本页' }}</button>
      <a v-if="selected.size" href="#selection">已选 {{ selected.size }} 项</a>
      <button v-if="selected.size" class="plain" @click="selected.clear()">清除全部</button>
    </div>
    <div v-if="pages>1" class="group">
      <button :disabled="page===1" @click="go(page-1)">上一页</button>
      <label>第 <input type="number" aria-label="页码" :value="page" min="1" :max="pages"
        @change="jump" @keydown.enter.prevent="jump"> / {{ pages }} 页</label>
      <button :disabled="page===pages" @click="go(page+1)">下一页</button>
    </div>
  </div>
  <div ref="grid" tabindex="-1" class="filegrid" role="group" :aria-busy="loading"
    :aria-label="loading?'目录预览':'文件列表，第 '+page+' 页'">
    <div class="fileline columns"><span>名称</span><span>大小</span><span>修改时间</span></div>
    <div v-for="e in rows" :key="e.absolutePath" class="fileline" :class="{chosen:!loading&&selected.has(e.absolutePath)}">
      <div class="name">
        <input v-if="checks" type="checkbox" :aria-label="'选择 '+title(e)" :disabled="loading"
          :checked="!loading&&selected.has(e.absolutePath)" @change="choose(e,true)">
        <button v-else-if="e.isDirectory||drive(e)" class="plain" :disabled="loading"
          :aria-label="'选择 '+title(e)" @click="choose(e,true)">选择</button>
        <span class="fileglyph" :class="{folder:e.isDirectory||drive(e)}" aria-hidden="true"></span>
        <button class="plain" :disabled="loading" @click="e.isDirectory||drive(e)?list(e.absolutePath):choose(e)"
          :title="title(e)">{{ title(e) }}</button>
      </div>
      <span>{{ size(e) }}</span><time>{{ date(e) }}</time>
    </div>
  </div>
  <template v-if="!loading&&loaded">
    <p v-if="!entries.length&&!error&&!cancelled" role="status">目录为空</p>
    <footer class="list-controls">
      <span role="status">{{ entries.length }} 个项目{{ pages>1?' · 第 '+page+' / '+pages+' 页':'' }}</span>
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
    <p>{{ first.isDirectory?'目录':first.isRegularFile===false?'其他类型':first.isRegularFile?'普通文件':'文件' }}
      · 大小 {{ size(first) }}<template v-if="first.fileSize!==null&&!first.isDirectory">（{{ first.fileSize.toLocaleString('zh-CN') }} 字节）</template>
      · 修改时间 {{ date(first) }}</p>
    <div v-if="canInspect" class="group">
      <button @click="inspect" :disabled="inspecting">{{ inspecting?'正在读取属性…':'刷新属性' }}</button>
      <span v-if="updated" role="status">属性已更新</span>
    </div>
    <p v-if="infoError" role="alert">{{ infoError }}</p>
    <button v-if="!stale" class="preview" aria-label="放大预览" @click="showLarge=true;large?.showModal()">
      <img v-if="icon.src.value" :src="icon.src.value" alt="文件预览">
      <span v-else>{{ icon.loading.value?'正在加载预览…':icon.error.value }}</span>
    </button>
  </template>
  <div v-if="stale" class="notice">
    <span>所选项目已不可用，请刷新目录或取消选择。</span>
    <button @click="list(path)">刷新目录</button>
  </div>
  <div v-else class="actions">
    <button @click="copyPaths">复制路径</button>
    <button v-if="first" :disabled="!!preparing" @click="download(fileDownload(first.absolutePath,files))">
      {{ preparing==='file'?'正在准备下载…':'下载' }}
    </button>
    <button v-if="first?.isDirectory" :disabled="!!preparing||!!links.busy.value" @click="exportLinks(first.absolutePath)">获取批量下载链接</button>
    <button v-if="archives||batch||first?.isDirectory" :disabled="!!preparing" @click="downloadSelection">
      {{ preparing==='archive'?'正在准备压缩包…':'下载压缩包' }}
    </button>
    <button v-if="preparing" @click="cancelPreparation">取消准备</button>
  </div>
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
.upload-tip {color:#526f86;font-size:14px;margin:0 0 12px}
.notice,.list-controls,.group {display:flex;align-items:center;gap:8px;flex-wrap:wrap}
.notice,.list-controls {justify-content:space-between;margin-bottom:12px;font-size:14px}
.notice {background:#eff6ff;padding:8px 12px;border-radius:8px;color:#155c99}
.notice span,.selection h2,.toolbar>div {overflow-wrap:anywhere;min-width:0}
.notice[role=alert] {background:#fff2ec;color:#8f370d}
.selection .heading button {flex-shrink:0}
.selection .group {margin-bottom:12px;font-size:14px;color:#155c99}
.list-controls button,.list-controls input {padding:6px 10px}
.list-controls input {width:5.5em}
.filegrid {scroll-margin-top:12px}
.fileline:not(.columns):hover {background:#f4f9ff}
.fileline.chosen:hover {background:#e2f0ff}
@media(max-width:660px){
  .group {gap:6px}
  .list-controls input {width:4em}
  .list-controls button,.list-controls input {padding:6px}
  .fileline>span {overflow-wrap:anywhere}
}
</style>
