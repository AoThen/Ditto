package middleware

import (
	"net/http"

	"github.com/gin-gonic/gin"
)

const (
	// defaultBodyLimit caps JSON request bodies for all endpoints. A single
	// authenticated (or anonymous, e.g. login/register) request can otherwise
	// be fed a huge body that Gin buffers fully into memory, letting one client
	// exhaust the server. 1 MB is far above any legitimate payload except
	// clip sync.
	defaultBodyLimit = 1 << 20

	// syncBodyLimit is the generous allowance for clip sync pushes, which
	// legitimately carry large batches of clipboard content.
	syncBodyLimit = 20 << 20

	// syncPath is the only endpoint allowed to exceed the default limit.
	syncPath = "/api/v1/clips/sync"
)

// BodyLimit wraps every request body in a size-limited reader. Exceeding the
// limit makes subsequent body reads fail with http.MaxBytesError, so handlers
// reject the oversized payload instead of buffering it.
func BodyLimit() gin.HandlerFunc {
	return func(c *gin.Context) {
		limit := defaultBodyLimit
		if c.Request.URL.Path == syncPath {
			limit = syncBodyLimit
		}
		c.Request.Body = http.MaxBytesReader(c.Writer, c.Request.Body, int64(limit))
		c.Next()
	}
}
