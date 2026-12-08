import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import Icon from '../ui/Icon.tsx'
import { Modal } from './Dialog.tsx'

// ---- Two-step Delete Library Confirmation ----
// request.kind: 'symbol'    → symbol library (.kicad_sym); unregister by
//                             default, opt-in checkbox removes the file
//               'component' → component library (workspace registration);
//                             never touches any file
export function DeleteLibraryModal({ request, onClose, onConfirm }: { request: {kind: 'symbol' | 'component'; lib: {name: string; file_path?: string}}; onClose(): void; onConfirm(deleteFile: boolean): void }) {
  const { t } = useTranslation()
  const [deleteFile, setDeleteFile] = useState(false)
  const { kind, lib } = request
  const isSymbol = kind === 'symbol'
  return (
    <Modal title={t('confirm.deleteLibraryTitle', { name: lib.name })} onClose={onClose}>
      <p className="delete-lib-hint">
        {isSymbol ? t('confirm.deleteLibraryHint') : t('confirm.deleteComponentLibraryHint')}
      </p>
      {isSymbol && (
        <label className={`delete-lib-file-option${deleteFile ? ' is-checked' : ''}`}>
          <input type="checkbox" checked={deleteFile}
            onChange={e => setDeleteFile(e.target.checked)} />
          <span>
            {t('confirm.deleteLibraryFile')}
            {lib.file_path && (
              <span className="delete-lib-file-path" title={lib.file_path}>
                {lib.file_path}
              </span>
            )}
          </span>
        </label>
      )}
      {isSymbol && deleteFile && (
        <p className="delete-lib-warning" role="alert">
          <Icon name="warning" size={14} />
          <span>{t('confirm.deleteLibraryFileWarning')}</span>
        </p>
      )}
      <div className="btn-row delete-lib-actions">
        <button type="button" className="btn-ghost" onClick={onClose}>{t('plugin.cancel')}</button>
        <button type="button" className="btn-primary confirm-danger"
          onClick={() => onConfirm(isSymbol ? deleteFile : false)}>
          {t('confirm.deleteLibraryOk')}
        </button>
      </div>
    </Modal>
  )
}
