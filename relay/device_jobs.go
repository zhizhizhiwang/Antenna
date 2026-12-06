package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"time"

	"github.com/google/uuid"
	"github.com/gorilla/websocket"
)

func (p *boardLink) transfer(ctx context.Context, job, file Object, purpose string) error {
	path := asString(file["path"])
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	size := intValue(file["size_bytes"])
	if size < 0 || size > p.maxBlob {
		return fmt.Errorf("object exceeds board limit of %d", p.maxBlob)
	}
	id := uuid.New()
	replies, stop := p.listen(id.String())
	defer stop()
	begin := Object{"type": "blob.begin", "transfer_id": id.String(), "object_id": file["id"], "purpose": purpose, "size_bytes": size, "sha256": file["sha256"], "media_type": file["media_type"], "job_id": job["job_id"], "deployment_id": job["deployment_id"]}
	if err = p.send(begin); err != nil {
		return err
	}
	if _, err = p.wait(ctx, replies, "blob.accept"); err != nil {
		return err
	}
	chunk := make([]byte, p.maxChunk)
	for offset := int64(0); offset < size; {
		if err = ctx.Err(); err != nil {
			return err
		}
		n := min(p.maxChunk, size-offset)
		if _, err = io.ReadFull(f, chunk[:n]); err != nil {
			return err
		}
		if err = p.write(websocket.BinaryMessage, packet(1, id, uint32(offset), chunk[:n])); err != nil {
			return err
		}
		offset += n
	}
	_, err = p.wait(ctx, replies, "blob.ready")
	return err
}

func (p *boardLink) RunJob(parent context.Context, job Object) (Object, error) {
	ctx, cancel := context.WithTimeout(parent, 90*time.Second)
	defer cancel()
	jobID := asString(job["job_id"])
	if controlTypes[asString(job["kind"])] != "" {
		return p.runControl(ctx, job)
	}
	isDeploy := job["kind"] == "deploy"
	command := Object{"job_id": jobID, "deployment_id": job["deployment_id"], "request_id": job["request_id"]}
	response := "app.result"
	var transferTime time.Duration
	if isDeploy {
		a := asObject(job["artifact"])
		if a == nil {
			return nil, errors.New("job missing artifact")
		}
		p.service.setStage(jobID, "transfer")
		started := time.Now()
		if err := p.transfer(ctx, job, a, "elf"); err != nil {
			return nil, err
		}
		transferTime = time.Since(started)
		for _, key := range []string{"build_profile", "host_abi", "target", "sha256"} {
			command[key] = a[key]
		}
		command["artifact_id"] = a["id"]
		command["type"] = "deploy.begin"
		command["inventory_revision"] = job["inventory_revision"]
		command["expected_active"] = job["expected_active"]
		p.service.setStage(jobID, "load")
		response = "deploy.result"
	} else {
		files := []Object{}
		switch a := job["inputs"].(type) {
		case []Object:
			files = a
		case []any:
			for _, v := range a {
				files = append(files, asObject(v))
			}
		}
		inputs := make([]string, 0, len(files))
		for _, file := range files {
			if err := p.transfer(ctx, job, file, "input"); err != nil {
				return nil, err
			}
			inputs = append(inputs, asString(file["id"]))
		}
		command["type"] = "app.invoke"
		command["operation"] = job["operation"]
		command["arguments"] = job["arguments"]
		command["input_ids"] = inputs
	}
	replies, stop := p.listen(jobID)
	defer stop()
	sent := time.Now()
	if err := p.send(command); err != nil {
		return nil, &DeviceError{Code: "UNKNOWN", Stage: "disconnected", Message: err.Error()}
	}
	result, err := p.wait(ctx, replies, response)
	if err != nil {
		return nil, err
	}
	if isDeploy {
		if result["deployment_id"] != job["deployment_id"] {
			return nil, &DeviceError{Code: "UNKNOWN", Stage: "start", Message: "mismatched deployment acknowledgement"}
		}
		active := Object{"deployment_id": job["deployment_id"], "artifact_id": command["artifact_id"], "sha256": command["sha256"], "operations": result["operations"], "channels": result["channels"]}
		if reported, ok := result["active_deployment"]; ok {
			active = asObject(reported)
			if reported != nil && active == nil {
				return nil, problem("UNKNOWN", "invalid active deployment in board acknowledgement")
			}
		}
		out := Object{"active_deployment": active, "deployment_id": job["deployment_id"],
			"transfer_ms": transferTime.Milliseconds(), "activation_ms": time.Since(sent).Milliseconds(), "metrics": result["metrics"], "_wire_order": result["_wire_order"]}
		for _, k := range []string{"previous_deployment", "persistence", "last_crash", "diagnostics", "completion"} {
			if v, ok := result[k]; ok {
				out[k] = v
			}
		}
		return out, nil
	}
	return Object{"deployment_id": job["deployment_id"], "value": result["value"], "output_ids": result["output_ids"]}, nil
}
