import {createApp} from 'vue'
import {watchLogin} from './session'
import ToolWorkspace from './ToolWorkspace.vue'
import './tools.css'

const root = document.querySelector<HTMLElement>('#app')!
const page = root.dataset.page!
if (!localStorage.getItem('username') || !localStorage.getItem('Token'))
  location.replace('/user/login?next=' + encodeURIComponent('/user/' + page))
else {
  const app=createApp(ToolWorkspace,{page})
  watchLogin(app,'/user/'+page)
  app.mount(root)
}
