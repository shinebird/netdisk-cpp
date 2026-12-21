<script setup lang="ts">
import {ref} from 'vue'
import AccountMenu from './AccountMenu.vue'
import Files from './Files.vue'
import Transfer from './Transfer.vue'
defineProps<{page: string}>()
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
<div class="shell"><nav aria-label="工作区"><a v-for="item in pages" :key="item.id" :href="'/user/'+item.id" :aria-current="item.id===page?'page':undefined"><img :src="'/user/img/'+item.icon+'.svg'" alt="">{{ item.label }}</a></nav>
<main><Files ref="task" v-if="page==='files'"/><Transfer ref="task" v-else :upload="page==='batchUploadFiles'"/></main><details class="character" @toggle="showCharacter=($event.target as HTMLDetailsElement).open"><summary>互动角色</summary><iframe v-if="showCharacter" title="互动角色" src="/user/character.html"></iframe></details></div>
</template>
