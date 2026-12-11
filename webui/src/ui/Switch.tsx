import { Switch } from '@base-ui/react/switch'

interface ToggleSwitchProps {
  id?: string
  checked: boolean
  disabled?: boolean
  ariaLabel: string
  testId?: string
  label?: string
  onCheckedChange(checked: boolean): void
}

export function ToggleSwitch({
  id,
  checked,
  disabled = false,
  ariaLabel,
  testId,
  label,
  onCheckedChange,
}: ToggleSwitchProps) {
  return (
    <Switch.Root
      id={id}
      nativeButton
      render={<button type="button" />}
      checked={checked}
      disabled={disabled}
      aria-label={ariaLabel}
      data-testid={testId}
      className="plugin-toggle"
      onCheckedChange={(next) => onCheckedChange(next)}
    >
      <span className="plugin-toggle-track">
        <Switch.Thumb className="plugin-toggle-thumb" />
      </span>
      {label !== undefined && <span>{label}</span>}
    </Switch.Root>
  )
}
