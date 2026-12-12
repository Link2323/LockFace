//go:build bindings

package main

// Wails runs a temporary program to inspect the exported methods.
// It must reach wails.Run without elevating or launching the installer.
func init() { generatingBindings = true }
