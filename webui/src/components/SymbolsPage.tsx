import type { ComponentProps } from 'react'
import Toolbar from './Toolbar.tsx'
import SymbolTable from './SymbolTable.tsx'

interface Props {
  toolbar: ComponentProps<typeof Toolbar>
  table: ComponentProps<typeof SymbolTable>
}

export default function SymbolsPage({ toolbar, table }: Props) {
  return <><Toolbar {...toolbar} /><SymbolTable {...table} /></>
}
