import Icon from '../../ui/Icon.tsx';

type PickerEvent = React.MouseEvent<HTMLElement> | React.KeyboardEvent<HTMLElement>
interface RelationProps {
  iconName: string; label: string; valueText: string; isEmpty: boolean; pillTone: string; pillText: string
  reasonText: string; locked: boolean; onClick?(event: PickerEvent): void; testid: string; dataStatus: string
  clickTitle: string; lockedTitle: string
}
export default function RelationCard({
  iconName, label, valueText, isEmpty, pillTone, pillText, reasonText,
  locked, onClick, testid, dataStatus, clickTitle, lockedTitle,
}: RelationProps) {
  const interactive = Boolean(onClick)
  return (
    <div
      className={`inspector-relation-card${interactive ? ' is-interactive' : ''}${locked ? ' is-locked' : ''}`}
      data-testid={testid}
      data-status={dataStatus}
      tabIndex={interactive ? 0 : undefined}
      role={interactive ? 'button' : undefined}
      title={locked ? lockedTitle : (reasonText || (interactive ? clickTitle : undefined))}
      onClick={onClick}
      onKeyDown={interactive ? (event) => {
        if (event.key !== 'Enter' && event.key !== ' ') return
        event.preventDefault()
        onClick?.(event)
      } : undefined}
    >
      <div className="inspector-relation-top">
        <Icon name={iconName} size={13} className="inspector-relation-icon" />
        <span className="inspector-relation-label">{label}</span>
        <span className={`status-pill ${pillTone}`}>
          {pillTone === 'ok' ? <Icon name="check" size={11} /> : null}
          {pillTone === 'warn' || pillTone === 'bad' ? <Icon name="warning" size={11} /> : null}
          <span>{pillText}</span>
        </span>
        {interactive ? (
          <span className="inspector-relation-edit" aria-hidden="true">
            <Icon name="edit" size={12} />
          </span>
        ) : null}
      </div>
      <div className={`inspector-relation-val${isEmpty ? ' is-empty' : ''}`} title={valueText}>
        {valueText}
      </div>
      {reasonText ? (
        <div className={`inspector-relation-reason tone-${pillTone}`} title={reasonText}>
          {reasonText}
        </div>
      ) : null}
    </div>
  )
}
