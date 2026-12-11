import {createApp} from 'vue'
import Workspace from './Workspace.vue'
import './workspace.css'

const root = document.querySelector<HTMLElement>('#app')!
createApp(Workspace, {loginPage: root.dataset.page === 'login'}).mount(root)
