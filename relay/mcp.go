package main

import (
	"context"
	"encoding/base64"
	"encoding/json"
	"net/http"
	"strings"

	"github.com/modelcontextprotocol/go-sdk/mcp"
)

var version = "0.3.0"

type toolSpec struct {
	name, description string
	required          []string
	fields            Object
}

func field(t string) Object { return Object{"type": t} }
func textField() Object     { return Object{"type": "string", "minLength": 1, "maxLength": 256} }
func toolCatalog() []toolSpec {
	id := textField()
	nullableID := Object{"type": []string{"string", "null"}, "minLength": 1}
	control := func(name, desc string, rollback bool) toolSpec {
		props := Object{"device_id": id, "request_id": Object{"type": "string", "minLength": 1, "maxLength": 95}, "expected_boot_id": id, "expected_active": nullableID}
		required := []string{"device_id", "request_id", "expected_boot_id", "expected_active"}
		if rollback {
			props["expected_previous"] = id
			required = append(required, "expected_previous")
		}
		return toolSpec{name, desc, required, props}
	}
	return []toolSpec{
		{"list_devices", "List authorized boards, including devices that are offline or have never connected.", nil, Object{}},
		{"list_skills", "List available versioned platform and peripheral skills.", nil, Object{}},
		{"inspect_device", "Inspect the board, confirmed pin bindings, skill IDs, boot and current application. Omit device_id to inspect the single authorized board.", nil, Object{"device_id": id}},
		{"get_skill", "Read a versioned platform or hardware skill and obtain scoped downloads for its attachments.", []string{"skill_id"}, Object{"skill_id": id}},
		{"prepare_upload", "Reserve an immutable binary upload. ELF requires target, build_profile and host_abi. Input requires deployment_id. PUT the exact bytes using the returned bearer token.", []string{"device_id", "kind", "size_bytes", "sha256", "media_type"}, Object{"device_id": id, "kind": Object{"enum": []string{"elf", "input"}}, "size_bytes": Object{"type": "integer", "minimum": 0}, "sha256": id, "media_type": id, "target": id, "build_profile": id, "host_abi": id, "deployment_id": id}},
		{"deploy_module", "Conditionally deploy a verified ELF to the board and return the asynchronous job. Use null expected_active for the first installation.", []string{"device_id", "artifact_id", "expected_active", "inventory_revision", "request_id"}, Object{"device_id": id, "artifact_id": id, "expected_active": Object{"type": []string{"string", "null"}, "minLength": 1}, "inventory_revision": Object{"type": "integer", "minimum": 0}, "request_id": id}},
		{"get_job", "Read the current stage, result, or board diagnostics of a deployment or invocation.", []string{"job_id"}, Object{"job_id": id}},
		{"invoke_module", "Run one advertised operation on a specific deployment. Optional input IDs refer to completed uploads for that deployment.", []string{"device_id", "deployment_id", "operation", "arguments", "request_id"}, Object{"device_id": id, "deployment_id": id, "operation": id, "arguments": field("object"), "input_ids": Object{"type": "array", "items": id, "uniqueItems": true, "maxItems": 16}, "request_id": id}},
		{"read_output", "Read one completed result object. Large outputs include an expiring file URL and bearer credential.", []string{"output_id"}, Object{"output_id": id}},
		{"open_channel", "Open an advertised continuous data channel on the running application. Connect to ws_url using channel_token as a bearer credential.", []string{"device_id", "deployment_id", "channel_name"}, Object{"device_id": id, "deployment_id": id, "channel_name": id}},
		{"close_channel", "Close a stream and release its device resources.", []string{"channel_id"}, Object{"channel_id": id}},
		control("stop_module", "Stop the inspected application and disable its automatic startup. Follow the returned job with get_job.", false),
		control("reboot_device", "Restart the inspected board. Completion requires a new boot ID.", false),
		control("rollback_module", "Restore the inspected previous healthy application under a new deployment ID.", true),
	}
}
func (s *Service) call(ctx context.Context, name string, a Object) (Object, error) {
	if v, ok := a["device_id"]; ok && asString(v) != s.cfg.DeviceID {
		return nil, problem("DEVICE_NOT_FOUND", "device unavailable")
	}
	switch name {
	case "list_devices":
		return s.listDevices()
	case "list_skills":
		return s.listSkills()
	case "stop_module", "reboot_device", "rollback_module":
		return s.submit(name, a)
	case "inspect_device":
		return s.inspect(s.cfg.DeviceID)
	case "get_skill":
		return s.skill(asString(a["skill_id"]))
	case "prepare_upload":
		return s.prepare(a)
	case "deploy_module":
		return s.submit("deploy", a)
	case "get_job":
		return s.job(asString(a["job_id"]))
	case "invoke_module":
		return s.submit("invoke", a)
	case "read_output":
		return s.readOutput(asString(a["output_id"]))
	case "open_channel":
		return s.openChannel(ctx, a)
	case "close_channel":
		return s.closeChannel(asString(a["channel_id"]))
	default:
		return nil, problem("UNKNOWN_TOOL", "tool unavailable")
	}
}
func toolResponse(o Object, isError bool) *mcp.CallToolResult {
	return &mcp.CallToolResult{IsError: isError, StructuredContent: o, Content: []mcp.Content{&mcp.TextContent{Text: objectJSON(o)}}}
}
func (s *Service) mcpHTTP() http.Handler {
	server := mcp.NewServer(&mcp.Implementation{Name: "Antenna Relay", Version: version}, &mcp.ServerOptions{Instructions: "Start with list_devices and inspect_device for confirmed wiring, skill IDs and running operations. Use get_skill for versioned instructions and attachment downloads. Poll get_job after changes."})
	s.addResources(server)
	for _, spec := range toolCatalog() {
		schema := Object{"type": "object", "properties": spec.fields, "additionalProperties": false}
		if len(spec.required) > 0 {
			schema["required"] = spec.required
		}
		validator, err := resolveSchema(schema)
		if err != nil {
			panic(err)
		}
		server.AddTool(&mcp.Tool{Name: spec.name, Description: spec.description, InputSchema: schema}, func(ctx context.Context, req *mcp.CallToolRequest) (*mcp.CallToolResult, error) {
			a := Object{}
			if len(req.Params.Arguments) > 0 {
				if err := json.Unmarshal(req.Params.Arguments, &a); err != nil {
					return toolResponse(Object{"code": "INVALID_ARGUMENTS", "message": err.Error()}, true), nil
				}
			}
			if err := validator.Validate(a); err != nil {
				return toolResponse(Object{"code": "INVALID_ARGUMENTS", "message": err.Error()}, true), nil
			}
			o, err := s.call(ctx, spec.name, a)
			if err != nil {
				return toolResponse(diagnostic(err), true), nil
			}
			if spec.name == "read_output" && strings.HasPrefix(asString(o["media_type"]), "image/") && o["base64"] != nil {
				b, _ := base64.StdEncoding.DecodeString(asString(o["base64"]))
				delete(o, "base64")
				r := toolResponse(o, false)
				r.Content = append(r.Content, &mcp.ImageContent{MIMEType: asString(o["media_type"]), Data: b})
				return r, nil
			}
			return toolResponse(o, false), nil
		})
	}
	h := mcp.NewStreamableHTTPHandler(func(*http.Request) *mcp.Server { return server }, &mcp.StreamableHTTPOptions{Stateless: true, JSONResponse: true})
	return http.NewCrossOriginProtection().Handler(http.MaxBytesHandler(h, 1<<20))
}
