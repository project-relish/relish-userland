//go:build !ios

package main

func raiseMemoryLimit(int) string { return "no memory limit set" }
