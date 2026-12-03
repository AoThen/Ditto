package middleware

import (
	"bytes"
	"io"
	"net/http"
	"net/http/httptest"
	"testing"

	"github.com/gin-gonic/gin"
)

func newBodyLimitRouter() *gin.Engine {
	r := gin.New()
	r.Use(BodyLimit())
	r.POST("/api/v1/login", func(c *gin.Context) {
		_, err := io.ReadAll(c.Request.Body)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"ok": true})
	})
	r.POST(syncPath, func(c *gin.Context) {
		n, err := io.Copy(io.Discard, c.Request.Body)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"ok": true, "bytes": n})
	})
	return r
}

func TestBodyLimit_RejectsOversizedDefaultBody(t *testing.T) {
	body := make([]byte, defaultBodyLimit+1)
	req := httptest.NewRequest(http.MethodPost, "/api/v1/login", bytes.NewReader(body))
	rec := httptest.NewRecorder()

	newBodyLimitRouter().ServeHTTP(rec, req)

	if rec.Code != http.StatusBadRequest {
		t.Fatalf("expected 400 from oversized body, got %d", rec.Code)
	}
}

func TestBodyLimit_AllowsSmallBody(t *testing.T) {
	req := httptest.NewRequest(http.MethodPost, "/api/v1/login", bytes.NewReader([]byte("small")))
	rec := httptest.NewRecorder()

	newBodyLimitRouter().ServeHTTP(rec, req)

	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200 for small body, got %d", rec.Code)
	}
}

func TestBodyLimit_SyncGetsLargerAllowance(t *testing.T) {
	// A body larger than the default limit but within the sync allowance must
	// pass through on the sync path.
	body := make([]byte, defaultBodyLimit+1024)
	req := httptest.NewRequest(http.MethodPost, syncPath, bytes.NewReader(body))
	rec := httptest.NewRecorder()

	newBodyLimitRouter().ServeHTTP(rec, req)

	if rec.Code != http.StatusOK {
		t.Fatalf("expected 200 for sync-sized body, got %d", rec.Code)
	}
}
