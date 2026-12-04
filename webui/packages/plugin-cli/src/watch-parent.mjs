// Windows may terminate the CLI without running a signal handler.
// The typecheck worker's IPC endpoint closes when its parent exits.
process.once('disconnect', () => process.exit(0))
