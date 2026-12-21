<script setup lang="ts">
import {ref} from 'vue'
import AccountMenu from './AccountMenu.vue'
import Files from './Files.vue'
import TransferTasks from './TransferTasks.vue'
import Transfer from './Transfer.vue'
const props=defineProps<{page: string}>()
const supported=ref(props.page==='transferTasks')
const pages = [
  {id:'files', label:'文件管理', icon:'netdisk'},
  {id:'downloadAndExtract', label:'下载并解压', icon:'download_and_extract'},
  {id:'batchUploadFiles', label:'批量上传', icon:'batch_upload_files'}
]
const showCharacter = ref(false)
const task=ref<{busy:boolean}>()
</script>
<template>
<header class="mast"><a class="brand" href="/user/index"><img src="/user/img/netdisk.svg" alt="">Netdisk</a><AccountMenu :active="task?.busy"/></header>
<div class="shell"><nav aria-label="工作区"><a v-for="item in pages" :key="item.id" :href="'/user/'+item.id" :aria-current="item.id===page?'page':undefined"><img :src="'/user/img/'+item.icon+'.svg'" alt="">{{ item.label }}</a>
<a v-if="supported" href="/user/transferTasks" :aria-current="page==='transferTasks'?'page':undefined"><svg width="21" height="21" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="m3 6 2 2 4-5M12 6h9M3 13h18M3 19h18"/></svg>后台任务</a></nav>
<main><TransferTasks v-if="page==='transferTasks'"/><Files ref="task" v-else-if="page==='files'" @tasks="supported=$event"/><Transfer ref="task" v-else @tasks="supported=$event" :upload="page==='batchUploadFiles'"/></main><details class="character" @toggle="showCharacter=($event.target as HTMLDetailsElement).open"><summary>互动角色</summary><iframe v-if="showCharacter" title="互动角色" src="/user/character.html"></iframe></details></div>
</template>
