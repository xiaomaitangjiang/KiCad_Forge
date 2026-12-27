import { useMemo } from 'react'
import { Menu } from '@base-ui/react/menu'
import { getOverlayPortalContainer } from './portal.ts'

interface AnchoredContextMenuProps {
  open: boolean
  x: number
  y: number
  className?: string
  onClose(): void
}

export function AnchoredContextMenu({
  open,
  x,
  y,
  className = '',
  onClose,
  children,
}: React.PropsWithChildren<AnchoredContextMenuProps>) {
  const virtualAnchor = useMemo(
    () => ({
      getBoundingClientRect: () => ({
        x,
        y,
        top: y,
        left: x,
        right: x,
        bottom: y,
        width: 0,
        height: 0,
        toJSON: () => ({ x, y, width: 0, height: 0 }),
      }),
    }),
    [x, y],
  )

  return (
    <Menu.Root
      open={open}
      modal={false}
      onOpenChange={(nextOpen) => {
        if (!nextOpen) onClose()
      }}
    >
      <Menu.Portal container={getOverlayPortalContainer()}>
        <Menu.Positioner
          anchor={virtualAnchor}
          side="bottom"
          align="start"
          sideOffset={0}
          style={{ zIndex: 400 }}
        >
          <Menu.Popup
            className={className}
            onContextMenu={(event) => event.preventDefault()}
          >
            {children}
          </Menu.Popup>
        </Menu.Positioner>
      </Menu.Portal>
    </Menu.Root>
  )
}

export { Menu as ContextMenuPrimitive }
