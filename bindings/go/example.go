//go:build ignore

package main

import (
	"context"
	"fmt"
	"log"
	"net"
	"time"

	rgtp "github.com/rawscript/red-giant/bindings/go"
)

func main() {
	if err := rgtp.Init(); err != nil {
		log.Fatalf("Failed to initialize RGTP: %v", err)
	}
	defer rgtp.Cleanup()

	fmt.Printf("RGTP Version: %s\n", rgtp.Version())

	sock, err := rgtp.NewSocket()
	if err != nil {
		log.Fatalf("NewSocket failed: %v", err)
	}
	defer sock.Close()

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	payload := []byte("Hello from Red Giant Transport Protocol (Go binding)")
	surface, err := rgtp.Expose(ctx, sock, payload)
	if err != nil {
		log.Fatalf("Expose failed: %v", err)
	}
	defer surface.Close()

	id, err := surface.ExposureID()
	if err != nil {
		log.Fatalf("ExposureID failed: %v", err)
	}
	fmt.Printf("Exposed %d bytes with Exposure_ID: %x\n", len(payload), id)

	_ = rgtp.Poll(ctx, surface, 100)
	_ = net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 9000}

	stats, err := surface.Stats()
	if err == nil {
		fmt.Printf("Bytes sent: %d, chunks sent: %d\n", stats.BytesSent, stats.ChunksSent)
	}
}
