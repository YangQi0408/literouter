import { StrictMode } from 'react'
import { createRoot } from 'react-dom/client'

import { App } from '@/App'
import { I18nProvider } from '@/lib/i18n'
import { ThemeProvider } from '@/lib/theme'
import { StoreProvider } from '@/store'
import '@/index.css'

const container = document.getElementById('root')
if (!container) throw new Error('the console needs a #root element to mount into')

createRoot(container).render(
  <StrictMode>
    <ThemeProvider>
      <I18nProvider>
        <StoreProvider>
          <App />
        </StoreProvider>
      </I18nProvider>
    </ThemeProvider>
  </StrictMode>,
)
