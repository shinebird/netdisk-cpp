import {createApp} from 'vue'
import ToolWorkspace from './ToolWorkspace.vue'
import './tools.css'

const root = document.querySelector<HTMLElement>('#app')!
const page = root.dataset.page!
if (!localStorage.getItem('username') || !localStorage.getItem('Token'))
  location.replace('/user/login?next=' + encodeURIComponent('/user/' + page))
else createApp(ToolWorkspace, {page}).mount(root)
