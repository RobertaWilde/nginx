/*
 * Copyright (C) Nginx, Inc.
 */


#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>


static ngx_int_t ngx_http_req_boundary_add_variables(ngx_conf_t *cf);
static ngx_int_t ngx_http_req_boundary_rejected_variable(
    ngx_http_request_t *r, ngx_http_variable_value_t *v, uintptr_t data);
static ngx_int_t ngx_http_req_boundary_reason_variable(
    ngx_http_request_t *r, ngx_http_variable_value_t *v, uintptr_t data);


static ngx_http_variable_t  ngx_http_req_boundary_vars[] = {

    { ngx_string("request_boundary_rejected"), NULL,
      ngx_http_req_boundary_rejected_variable, 0,
      NGX_HTTP_VAR_NOCACHEABLE, 0 },

    { ngx_string("request_boundary_reason"), NULL,
      ngx_http_req_boundary_reason_variable, 0,
      NGX_HTTP_VAR_NOCACHEABLE, 0 },

      ngx_http_null_variable
};


static ngx_http_module_t  ngx_http_req_boundary_module_ctx = {
    ngx_http_req_boundary_add_variables,    /* preconfiguration */
    NULL,                                   /* postconfiguration */

    NULL,                                   /* create main configuration */
    NULL,                                   /* init main configuration */

    NULL,                                   /* create server configuration */
    NULL,                                   /* merge server configuration */

    NULL,                                   /* create location configuration */
    NULL                                    /* merge location configuration */
};


ngx_module_t  ngx_http_req_boundary_module = {
    NGX_MODULE_V1,
    &ngx_http_req_boundary_module_ctx,      /* module context */
    NULL,                                   /* module directives */
    NGX_HTTP_MODULE,                        /* module type */
    NULL,                                   /* init master */
    NULL,                                   /* init module */
    NULL,                                   /* init process */
    NULL,                                   /* init thread */
    NULL,                                   /* exit thread */
    NULL,                                   /* exit process */
    NULL,                                   /* exit master */
    NGX_MODULE_V1_PADDING
};


static ngx_int_t
ngx_http_req_boundary_add_variables(ngx_conf_t *cf)
{
    ngx_http_variable_t  *var, *v;

    for (v = ngx_http_req_boundary_vars; v->name.len; v++) {
        var = ngx_http_add_variable(cf, &v->name, v->flags);
        if (var == NULL) {
            return NGX_ERROR;
        }

        var->get_handler = v->get_handler;
        var->data = v->data;
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_req_boundary_rejected_variable(ngx_http_request_t *r,
    ngx_http_variable_value_t *v, uintptr_t data)
{
    ngx_http_connection_t  *hc;

    (void) data;

    hc = r->http_connection;

    v->valid = 1;
    v->no_cacheable = 0;
    v->not_found = 0;

    if (hc != NULL && hc->boundary_rejected) {
        v->data = (u_char *) "1";
        v->len = 1;

    } else {
        v->data = (u_char *) "0";
        v->len = 1;
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_req_boundary_reason_variable(ngx_http_request_t *r,
    ngx_http_variable_value_t *v, uintptr_t data)
{
    ngx_http_connection_t  *hc;

    (void) data;

    hc = r->http_connection;

    v->valid = 1;
    v->no_cacheable = 0;
    v->not_found = 0;

    if (hc != NULL && hc->boundary_reason != NULL) {
        v->data = (u_char *) hc->boundary_reason;
        v->len = ngx_strlen(hc->boundary_reason);

    } else {
        v->data = (u_char *) "none";
        v->len = 4;
    }

    return NGX_OK;
}
