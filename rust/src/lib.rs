//! usyseek native bridge: Qdrant Edge embedded engine + HuggingFace tokenizer + resvg, exposed over a small C ABI.
//! All structured data crosses the boundary as UTF-8 JSON; bulk numeric data (vectors, ids, pixels) as raw slices.

mod svg;

use std::borrow::Cow;
use std::collections::{HashMap, HashSet};
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::ptr;
use std::slice;
use std::sync::{Arc, Mutex};

use qdrant_edge::{
    AnyVariants, Condition, CountRequestBuilder, CreateIndex, DEFAULT_VECTOR_NAME, Direction,
    Distance, EdgeConfigBuilder, EdgeOptimizersConfig, EdgeShard, EdgeVectorParamsBuilder,
    FacetRequestBuilder, FacetValue, FieldCondition, FieldIndexOperations, Filter, HnswIndexConfig,
    JsonPath, Match, Memory, NamedQuery, OrderBy, OrderByInterface, Payload, PayloadFieldSchema,
    PayloadOps, PayloadSchemaParams, PayloadSchemaType, PointId, PointInsertOperations,
    PointOperations, PointStruct, PointStructPersisted, QueryBatchRequest, QueryEnum,
    QueryRequestBuilder, RetrieveRequestBuilder, ScoringQuery, ScrollRequestBuilder, SearchParams,
    SetPayloadOp, TextIndexParamsBuilder, TokenizerType, UpdateOperation, ValueVariants,
    VectorInternal, VectorStorageDatatype, VectorStructInternal, WithPayloadInterface, WithVector,
};
use serde_json::{Map as JsonMap, Value as Json};
use tokenizers::{EncodeOptions, PaddingParams, Tokenizer, TruncationParams};

// ---------------------------------------------------------------------------------------------
// ABI helpers
// ---------------------------------------------------------------------------------------------

#[repr(C)]
pub struct UsyStr {
    pub ptr: *const u8,
    pub len: usize,
}

impl UsyStr {
    fn as_str(&self) -> &str {
        if self.ptr.is_null() || self.len == 0 {
            return "";
        }
        std::str::from_utf8(unsafe { slice::from_raw_parts(self.ptr, self.len) }).unwrap_or("")
    }
}

/// Owned buffer handed to C++; must be released with `usy_buf_free`.
#[repr(C)]
pub struct UsyBuf {
    pub ptr: *mut u8,
    pub len: usize,
    pub cap: usize,
}

impl UsyBuf {
    fn empty() -> Self {
        Self {
            ptr: ptr::null_mut(),
            len: 0,
            cap: 0,
        }
    }
    fn from_string(s: String) -> Self {
        Self::from_bytes(s.into_bytes())
    }
    fn from_bytes(mut v: Vec<u8>) -> Self {
        let out = Self {
            ptr: v.as_mut_ptr(),
            len: v.len(),
            cap: v.capacity(),
        };
        std::mem::forget(v);
        out
    }
}

unsafe fn slice_from<'a, T>(ptr: *const T, len: usize) -> Result<&'a [T], String> {
    if len == 0 {
        Ok(&[])
    } else if ptr.is_null() {
        Err("null slice pointer with non-zero length".into())
    } else {
        Ok(unsafe { slice::from_raw_parts(ptr, len) })
    }
}

unsafe fn qdrant_ref<'a>(q: *mut UsyQdrant) -> Result<&'a UsyQdrant, String> {
    if q.is_null() {
        Err("null qdrant handle".into())
    } else {
        Ok(unsafe { &*q })
    }
}

/// Frees a buffer previously allocated by Rust and returned via `UsyBuf`.
///
/// # Safety
///
/// `b` must either have `b.ptr == null` or originate from a Rust `UsyBuf` returned by this library and not yet freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_buf_free(b: UsyBuf) {
    if !b.ptr.is_null() {
        drop(unsafe { Vec::from_raw_parts(b.ptr, b.len, b.cap) });
    }
}

unsafe fn write_out(out: *mut UsyBuf, s: String) {
    if !out.is_null() {
        unsafe { *out = UsyBuf::from_string(s) };
    }
}

unsafe fn write_bytes(out: *mut UsyBuf, v: Vec<u8>) {
    if !out.is_null() {
        unsafe { *out = UsyBuf::from_bytes(v) };
    }
}

/// Runs `f`, writing either its JSON result or the error message into `out`. Returns 0 on success.
fn run<F>(out: *mut UsyBuf, f: F) -> i32
where
    F: FnOnce() -> Result<String, String>,
{
    match f() {
        Ok(s) => {
            unsafe { write_out(out, s) };
            0
        }
        Err(e) => {
            unsafe { write_out(out, e) };
            1
        }
    }
}

/// Runs `f`, writing either raw JSON bytes or the error message into `out`. Returns 0 on success.
fn run_bytes<F>(out: *mut UsyBuf, f: F) -> i32
where
    F: FnOnce() -> Result<Vec<u8>, String>,
{
    match f() {
        Ok(v) => {
            unsafe { write_bytes(out, v) };
            0
        }
        Err(e) => {
            unsafe { write_out(out, e) };
            1
        }
    }
}

fn err<E: std::fmt::Display>(e: E) -> String {
    e.to_string()
}

// ---------------------------------------------------------------------------------------------
// Qdrant Edge
// ---------------------------------------------------------------------------------------------

pub struct UsyQdrant {
    root: PathBuf,
    shards: Mutex<HashMap<String, Arc<EdgeShard>>>,
}

const F_NAME: &str = "n";
const F_ANCESTORS: &str = "a";
const F_TAGS: &str = "t";
const F_KIND: &str = "k";
const F_MTIME: &str = "m";

fn is_unsafe_collection_char(c: char) -> bool {
    matches!(c, '/' | '\\' | ':' | '*' | '?' | '"' | '<' | '>' | '|') || c.is_control()
}

fn sanitize_collection_name(name: &str) -> Result<Cow<'_, str>, String> {
    if name.is_empty() || name == "." || name == ".." {
        return Err("invalid collection name".into());
    }
    if !name.chars().any(is_unsafe_collection_char) {
        return Ok(Cow::Borrowed(name));
    }
    let clean: String = name
        .chars()
        .map(|c| if is_unsafe_collection_char(c) { '_' } else { c })
        .collect();
    if clean.is_empty() || clean == "." || clean == ".." {
        return Err("invalid collection name".into());
    }
    Ok(Cow::Owned(clean))
}

fn shard_exists_on_disk(dir: &Path) -> bool {
    dir.join("edge_config.json").is_file() || dir.join("segments").is_dir()
}

fn create_edge_shard(dir: &Path, dim: usize) -> Result<EdgeShard, String> {
    let cfg = EdgeConfigBuilder::new()
        .vector(
            DEFAULT_VECTOR_NAME,
            EdgeVectorParamsBuilder::new(dim, Distance::Cosine)
                .memory(Memory::Cold)
                .datatype(VectorStorageDatatype::Float16)
                .build(),
        )
        .payload_memory(Memory::Cold)
        .hnsw_config({
            #[allow(deprecated)]
            HnswIndexConfig {
                m: 0,
                ef_construct: Some(100),
                full_scan_threshold: 10000,
                max_indexing_threads: 0,
                on_disk: None,
                memory: Some(Memory::Cold),
                payload_m: None,
                inline_storage: None,
                indexing_algorithm: None,
                indexing_effort: None,
            }
        })
        .optimizers(EdgeOptimizersConfig {
            deleted_threshold: Some(0.2),
            vacuum_min_vector_number: Some(1000),
            default_segment_number: Some(0),
            max_segment_size: None,
            indexing_threshold: Some(10000),
            prevent_unoptimized: None,
        })
        .build();

    let shard = EdgeShard::new(dir, cfg).map_err(err)?;
    let create_idx = |field: &str, schema: PayloadFieldSchema| -> Result<(), String> {
        let field_name = json_path(field)?;
        shard
            .update(UpdateOperation::FieldIndexOperation(
                FieldIndexOperations::CreateIndex(CreateIndex {
                    field_name,
                    field_schema: Some(schema),
                }),
            ))
            .map_err(err)
    };
    create_idx(
        F_TAGS,
        PayloadFieldSchema::FieldType(PayloadSchemaType::Keyword),
    )?;
    create_idx(
        F_ANCESTORS,
        PayloadFieldSchema::FieldType(PayloadSchemaType::Keyword),
    )?;
    create_idx(
        F_KIND,
        PayloadFieldSchema::FieldType(PayloadSchemaType::Integer),
    )?;
    create_idx(
        F_MTIME,
        PayloadFieldSchema::FieldType(PayloadSchemaType::Integer),
    )?;
    create_idx(
        F_NAME,
        PayloadFieldSchema::FieldParams(PayloadSchemaParams::Text(
            TextIndexParamsBuilder::new()
                .tokenizer(TokenizerType::Prefix)
                .lowercase(true)
                .min_token_len(1)
                .max_token_len(32)
                .build(),
        )),
    )?;
    shard.flush().map_err(err)?;
    Ok(shard)
}

impl UsyQdrant {
    fn resolve_collection(&self, name: &str) -> Result<(String, PathBuf), String> {
        let key = sanitize_collection_name(name)?.into_owned();
        let dir = self.root.join(&key);
        Ok((key, dir))
    }

    fn collection_dir(&self, name: &str) -> Result<PathBuf, String> {
        Ok(self.resolve_collection(name)?.1)
    }

    fn get_or_load_shard(&self, name: &str) -> Result<Arc<EdgeShard>, String> {
        let (key, dir) = self.resolve_collection(name)?;
        let mut shards = self
            .shards
            .lock()
            .map_err(|_| "shard lock poisoned".to_string())?;
        if let Some(shard) = shards.get(&key) {
            return Ok(Arc::clone(shard));
        }
        if !shard_exists_on_disk(&dir) {
            return Err(format!("collection '{name}' does not exist"));
        }
        // Keep at most the active model's shard mapped so switching models doesn't hold stale mmaps open.
        for (_, old) in shards.drain() {
            let _ = old.flush();
            drop(old);
        }
        let shard = Arc::new(EdgeShard::load(&dir, None).map_err(err)?);
        shards.insert(key, Arc::clone(&shard));
        Ok(shard)
    }

    fn flush_target(&self, name: &str) -> Result<(), String> {
        let targets: Vec<Arc<EdgeShard>> = if name.is_empty() {
            let shards = self
                .shards
                .lock()
                .map_err(|_| "shard lock poisoned".to_string())?;
            shards.values().cloned().collect()
        } else {
            let key = sanitize_collection_name(name)?;
            let shards = self
                .shards
                .lock()
                .map_err(|_| "shard lock poisoned".to_string())?;
            shards.get(key.as_ref()).cloned().into_iter().collect()
        };
        for shard in targets {
            shard.flush().map_err(err)?;
        }
        Ok(())
    }

    fn close_all(&self) -> Result<(), String> {
        let drained: Vec<(String, Arc<EdgeShard>)> = {
            let mut shards = self
                .shards
                .lock()
                .map_err(|_| "shard lock poisoned".to_string())?;
            shards.drain().collect()
        };
        let mut first_err: Option<String> = None;
        for (_, shard) in drained {
            if let Err(e) = shard.flush()
                && first_err.is_none()
            {
                first_err = Some(e.to_string());
            }
            drop(shard);
        }
        if let Some(e) = first_err {
            return Err(e);
        }
        Ok(())
    }
}

fn write_payload_json(buf: &mut Vec<u8>, p: Option<Payload>) -> Result<(), String> {
    match p {
        Some(p) => serde_json::to_writer(buf, &p.0).map_err(err),
        None => {
            buf.extend_from_slice(b"{}");
            Ok(())
        }
    }
}

fn id_to_u64(id: PointId) -> u64 {
    match id {
        PointId::NumId(n) => n,
        PointId::Uuid(_) => 0,
    }
}

fn json_path(s: &str) -> Result<JsonPath, String> {
    s.parse::<JsonPath>()
        .map_err(|_| format!("invalid json path '{s}'"))
}

fn field_match(field: &str, m: Match) -> Result<Condition, String> {
    Ok(Condition::Field(FieldCondition::new_match(
        json_path(field)?,
        m,
    )))
}

/// Filter description:
/// { "kind": 0|1, "tags_all": [..], "tags_none": [..], "dirs": [..] (any), "dirs_none": [..], "names": [..] (all, prefix text) }
fn build_filter(f: Option<&Json>) -> Result<Option<Filter>, String> {
    let Some(f) = f else { return Ok(None) };
    let mut must: Vec<Condition> = Vec::new();
    let mut must_not: Vec<Condition> = Vec::new();

    if let Some(k) = f.get("kind").and_then(|k| k.as_i64()) {
        must.push(field_match(
            F_KIND,
            Match::new_value(ValueVariants::Integer(k)),
        )?);
    }
    if let Some(arr) = f.get("tags_all").and_then(|x| x.as_array()) {
        for t in arr.iter().filter_map(|s| s.as_str()) {
            must.push(field_match(
                F_TAGS,
                Match::new_value(ValueVariants::String(t.to_owned())),
            )?);
        }
    }
    if let Some(arr) = f.get("tags_none").and_then(|x| x.as_array())
        && arr.iter().any(|s| s.as_str().is_some())
    {
        must_not.push(field_match(
            F_TAGS,
            Match::new_any(AnyVariants::Strings(
                arr.iter()
                    .filter_map(|s| s.as_str().map(str::to_owned))
                    .collect(),
            )),
        )?);
    }
    if let Some(arr) = f.get("dirs").and_then(|x| x.as_array())
        && arr.iter().any(|s| s.as_str().is_some())
    {
        must.push(field_match(
            F_ANCESTORS,
            Match::new_any(AnyVariants::Strings(
                arr.iter()
                    .filter_map(|s| s.as_str().map(str::to_owned))
                    .collect(),
            )),
        )?);
    }
    if let Some(arr) = f.get("dirs_none").and_then(|x| x.as_array())
        && arr.iter().any(|s| s.as_str().is_some())
    {
        must_not.push(field_match(
            F_ANCESTORS,
            Match::new_any(AnyVariants::Strings(
                arr.iter()
                    .filter_map(|s| s.as_str().map(str::to_owned))
                    .collect(),
            )),
        )?);
    }
    if let Some(arr) = f.get("names").and_then(|x| x.as_array()) {
        for n in arr.iter().filter_map(|s| s.as_str()) {
            must.push(field_match(F_NAME, Match::new_text(n))?);
        }
    }

    if must.is_empty() && must_not.is_empty() {
        return Ok(None);
    }
    Ok(Some(Filter {
        should: None,
        min_should: None,
        must: (!must.is_empty()).then_some(must),
        must_not: (!must_not.is_empty()).then_some(must_not),
    }))
}

fn payload_selector(fields: Option<&Json>) -> Result<WithPayloadInterface, String> {
    let Some(arr) = fields.and_then(|x| x.as_array()) else {
        return Ok(WithPayloadInterface::Bool(true));
    };
    let paths: Vec<JsonPath> = arr
        .iter()
        .filter_map(|s| s.as_str())
        .map(json_path)
        .collect::<Result<Vec<_>, _>>()?;
    if paths.is_empty() {
        Ok(WithPayloadInterface::Bool(true))
    } else {
        Ok(WithPayloadInterface::Fields(paths))
    }
}

/// Opens a local Qdrant Edge storage root directory and returns an owned handle, or null with error text in `out`.
///
/// # Safety
///
/// `dir` (when non-empty) must point to valid readable bytes; `out` may be null or a valid writable `UsyBuf`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_open(dir: UsyStr, out: *mut UsyBuf) -> *mut UsyQdrant {
    let dir = dir.as_str();
    if dir.is_empty() {
        unsafe { write_out(out, "empty database directory".into()) };
        return ptr::null_mut();
    }
    let root = PathBuf::from(dir);
    if let Err(e) = fs::create_dir_all(&root) {
        unsafe { write_out(out, e.to_string()) };
        return ptr::null_mut();
    }
    Box::into_raw(Box::new(UsyQdrant {
        root,
        shards: Mutex::new(HashMap::new()),
    }))
}

/// Flushes and closes all open edge shards, releasing file locks without freeing the `UsyQdrant` handle itself.
///
/// # Safety
///
/// `q` must be null or valid; `out` must be null or uniquely writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_close_all(q: *mut UsyQdrant, out: *mut UsyBuf) -> i32 {
    run(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        q.close_all()?;
        Ok("ok".to_owned())
    })
}

/// Frees a `UsyQdrant` handle returned by `usy_qd_open` (flushing any still-open shards first).
///
/// # Safety
///
/// `q` must be null or a live pointer returned by `usy_qd_open` that has not yet been freed or used concurrently.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_free(q: *mut UsyQdrant) {
    if !q.is_null() {
        let boxed = unsafe { Box::from_raw(q) };
        let _ = boxed.close_all();
        drop(boxed);
    }
}

/// Flushes WAL and segments to disk for `name` (or all open shards when `name` is empty).
///
/// # Safety
///
/// `q` must be null or valid; `name`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_flush(q: *mut UsyQdrant, name: UsyStr, out: *mut UsyBuf) -> i32 {
    let name = name.as_str();
    run(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        q.flush_target(name)?;
        Ok("ok".to_owned())
    })
}

/// Synchronously runs Qdrant Edge optimizers and flushes the shard for `name`.
///
/// # Safety
///
/// `q` must be null or valid; `name`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_optimize(q: *mut UsyQdrant, name: UsyStr, out: *mut UsyBuf) -> i32 {
    let name = name.as_str();
    run(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let dir = q.collection_dir(name)?;
        if !shard_exists_on_disk(&dir) {
            return Ok("ok".to_owned());
        }
        let shard = q.get_or_load_shard(name)?;
        shard.optimize().map_err(err)?;
        shard.flush().map_err(err)?;
        Ok("ok".to_owned())
    })
}

/// Ensures `name` exists. When `dim == 0` and the collection does not exist, returns `2` without creating it.
///
/// # Safety
///
/// `q` must be null or valid; `name` (when non-empty) must point to valid readable bytes; `out` must be null or uniquely writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_ensure_collection(
    q: *mut UsyQdrant,
    name: UsyStr,
    dim: u64,
    out: *mut UsyBuf,
) -> i32 {
    let Ok(q) = (unsafe { qdrant_ref(q) }) else {
        unsafe { write_out(out, "null qdrant handle".into()) };
        return 1;
    };
    let name = name.as_str();
    let res: Result<String, (i32, String)> = (|| {
        let (key, dir) = q.resolve_collection(name).map_err(|e| (1, e))?;
        let mut shards = q
            .shards
            .lock()
            .map_err(|_| (1, "shard lock poisoned".to_owned()))?;
        if shards.contains_key(&key) {
            return Ok("exists".to_owned());
        }
        if shard_exists_on_disk(&dir) {
            for (_, old) in shards.drain() {
                let _ = old.flush();
                drop(old);
            }
            let shard = Arc::new(EdgeShard::load(&dir, None).map_err(|e| (1, err(e)))?);
            shards.insert(key, shard);
            return Ok("exists".to_owned());
        }
        if dim == 0 {
            return Err((2, "collection does not exist and requires dims".to_owned()));
        }

        for (_, old) in shards.drain() {
            let _ = old.flush();
            drop(old);
        }
        let shard = create_edge_shard(&dir, dim as usize).map_err(|e| (1, e))?;

        shards.insert(key, Arc::new(shard));
        Ok("created".to_owned())
    })();
    match res {
        Ok(s) => {
            unsafe { write_out(out, s) };
            0
        }
        Err((code, msg)) => {
            unsafe { write_out(out, msg) };
            code
        }
    }
}

/// Verifies that collection `name` either does not exist on disk yet or loads cleanly into memory.
///
/// # Safety
///
/// `q` must be null or valid; `name`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_check_collection(
    q: *mut UsyQdrant,
    name: UsyStr,
    out: *mut UsyBuf,
) -> i32 {
    let name = name.as_str();
    run(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let dir = q.collection_dir(name)?;
        if !shard_exists_on_disk(&dir) {
            return Ok("missing".to_owned());
        }
        let _ = q.get_or_load_shard(name)?;
        Ok("ok".to_owned())
    })
}

/// payloads: JSON array (one object per point, same order as ids).
///
/// # Safety
///
/// `q` must be null or valid; when `count > 0`, `ids` must point to `count` `u64`s and `vectors` to `count * dim` `f32`s; `name`/`payloads`/`out` must be valid for this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_upsert(
    q: *mut UsyQdrant,
    name: UsyStr,
    ids: *const u64,
    count: usize,
    vectors: *const f32,
    dim: usize,
    payloads: UsyStr,
    out: *mut UsyBuf,
) -> i32 {
    let name = name.as_str();
    let payloads = payloads.as_str();
    run(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let total_floats = count
            .checked_mul(dim)
            .ok_or_else(|| "vector slice size overflow".to_string())?;
        let ids = unsafe { slice_from(ids, count) }?;
        let vectors = unsafe { slice_from(vectors, total_floats) }?;
        if count == 0 {
            return Ok("ok".to_owned());
        }
        let arr: Vec<Json> = serde_json::from_str(payloads).map_err(err)?;
        if arr.len() != count {
            return Err("payload count mismatch".into());
        }
        let shard = q.get_or_load_shard(name)?;
        let points: Vec<PointStructPersisted> = arr
            .into_iter()
            .enumerate()
            .map(|(i, p)| {
                let obj = if p.is_object() {
                    p
                } else {
                    Json::Object(JsonMap::new())
                };
                PointStruct::new(ids[i], vectors[i * dim..(i + 1) * dim].to_vec(), obj).into()
            })
            .collect();
        shard
            .update(UpdateOperation::PointOperation(
                PointOperations::UpsertPoints(PointInsertOperations::PointsList(points)),
            ))
            .map_err(err)?;
        Ok("ok".to_owned())
    })
}

const TAG_REF_SCROLL_PAGE: usize = 256;
const MAX_TAG_REF_SAMPLES: usize = 1024;
const BG_MEAN_SAMPLES: usize = 256;
const ROCCHIO_GAMMA: f64 = 0.30;
const ROCCHIO_MIN_BG: usize = 4;
const ROCCHIO_FULL_BG: usize = 32;
const MIN_FUSION_POOL: usize = 2000;

struct QuerySignal {
    vector: Vec<f32>,
    positive: bool,
}

fn extract_dense_vector(v: Option<VectorStructInternal>) -> Option<Vec<f32>> {
    match v {
        Some(VectorStructInternal::Single(vec)) => Some(vec),
        Some(VectorStructInternal::Named(mut m)) => match m.remove(DEFAULT_VECTOR_NAME) {
            Some(VectorInternal::Dense(vec)) => Some(vec),
            _ => None,
        },
        _ => None,
    }
}

fn l2_normalize(v: &mut [f32]) -> bool {
    if v.is_empty() {
        return false;
    }
    let mut norm_sq = 0.0f64;
    for &x in v.iter() {
        if !x.is_finite() {
            return false;
        }
        norm_sq += f64::from(x) * f64::from(x);
    }
    let norm = norm_sq.sqrt();
    if !norm.is_finite() || norm <= 1e-12 {
        return false;
    }
    let inv = 1.0 / norm;
    for x in v.iter_mut() {
        *x = (f64::from(*x) * inv) as f32;
    }
    true
}

fn dot_f32(a: &[f32], b: &[f32]) -> f64 {
    a.iter()
        .zip(b.iter())
        .map(|(&x, &y)| f64::from(x) * f64::from(y))
        .sum()
}

fn log_sigmoid(z: f64) -> f64 {
    if z >= 0.0 {
        -(-z).exp().ln_1p()
    } else {
        z - z.exp().ln_1p()
    }
}

fn parse_unique_strings(val: Option<&Json>) -> Vec<String> {
    let Some(arr) = val.and_then(|v| v.as_array()) else {
        return Vec::new();
    };
    let mut out = Vec::with_capacity(arr.len());
    let mut seen = HashSet::with_capacity(arr.len());
    for item in arr {
        if let Some(s) = item.as_str()
            && !s.is_empty()
            && seen.insert(s)
        {
            out.push(s.to_owned());
        }
    }
    out
}

/// Computes the mean of up to `max_points` L2-normalized dense vectors matching `filter`.
/// Scrolling in Qdrant's default `PointId` order is deterministic and uniform because point IDs
/// are `rapidhash` digests of file paths.
fn scroll_mean_vector(
    shard: &EdgeShard,
    filter: Option<Filter>,
    max_points: usize,
) -> Result<(Vec<f32>, usize), String> {
    let mut sum: Vec<f64> = Vec::new();
    let mut count: usize = 0;
    let mut next_offset: Option<PointId> = None;

    while count < max_points {
        let page_limit = (max_points - count).min(TAG_REF_SCROLL_PAGE);
        let mut b = ScrollRequestBuilder::new()
            .limit(page_limit)
            .with_payload(WithPayloadInterface::Bool(false))
            .with_vector(WithVector::Bool(true));
        if let Some(ref f) = filter {
            b = b.filter(f.clone());
        }
        if let Some(off) = next_offset {
            b = b.offset(off);
        }
        let (records, next_id) = shard.scroll(b.build()).map_err(err)?;
        if records.is_empty() {
            break;
        }
        for rec in records {
            let Some(mut v) = extract_dense_vector(rec.vector) else {
                continue;
            };
            if !l2_normalize(&mut v) {
                continue;
            }
            if sum.is_empty() {
                sum.resize(v.len(), 0.0);
            } else if sum.len() != v.len() {
                return Err("inconsistent vector dimensions in collection".into());
            }
            for (acc, &val) in sum.iter_mut().zip(v.iter()) {
                *acc += f64::from(val);
            }
            count += 1;
            if count >= max_points {
                break;
            }
        }
        next_offset = next_id;
        if next_offset.is_none() {
            break;
        }
    }

    if count == 0 {
        return Ok((Vec::new(), 0));
    }
    let inv = 1.0 / (count as f64);
    let mean: Vec<f32> = sum.into_iter().map(|x| (x * inv) as f32).collect();
    Ok((mean, count))
}

/// Builds a Rocchio tag-reference vector: `normalize(tag_mean - gamma * bg_mean)`.
/// Subtracting the dataset background mean cancels CLIP's narrow-cone anisotropy and shared
/// library style bias without aggressively penalizing untagged positives.
fn rocchio_vector(
    tag_mean: &[f32],
    bg_mean: Option<&[f32]>,
    bg_count: usize,
) -> Result<Vec<f32>, String> {
    if tag_mean.is_empty() {
        return Err("empty tag mean vector".into());
    }
    let gamma = if bg_count >= ROCCHIO_MIN_BG {
        ROCCHIO_GAMMA * (bg_count.min(ROCCHIO_FULL_BG) as f64 / ROCCHIO_FULL_BG as f64)
    } else {
        0.0
    };

    if gamma > 0.0
        && let Some(bg) = bg_mean
        && bg.len() == tag_mean.len()
    {
        let mut shifted: Vec<f32> = tag_mean
            .iter()
            .zip(bg.iter())
            .map(|(&p, &n)| (f64::from(p) - gamma * f64::from(n)) as f32)
            .collect();
        if dot_f32(&shifted, tag_mean) > 0.0 && l2_normalize(&mut shifted) {
            return Ok(shifted);
        }
    }

    let mut fallback = tag_mean.to_vec();
    if !l2_normalize(&mut fallback) {
        return Err("tag reference vectors cancel out to zero".into());
    }
    Ok(fallback)
}

/// Late score fusion over a candidate pool: computes exact cosine similarity per signal,
/// z-score normalizes each signal across the pool (eliminating the CLIP text/image modality gap),
/// and combines signals via geometric mean of sigmoids (soft-AND).
fn fuse_signals(candidates: &[(PointId, Vec<f32>)], signals: &[QuerySignal]) -> Vec<(PointId, f32)> {
    let n = candidates.len();
    if n == 0 || signals.is_empty() {
        return Vec::new();
    }
    let mut acc_log = vec![0.0f64; n];
    let mut raw = vec![0.0f64; n];

    for sig in signals {
        let mut mean = 0.0f64;
        let mut m2 = 0.0f64;
        for (i, (_, vec)) in candidates.iter().enumerate() {
            let s = dot_f32(vec, &sig.vector);
            raw[i] = s;
            let k = (i + 1) as f64;
            let delta = s - mean;
            mean += delta / k;
            let delta2 = s - mean;
            m2 += delta * delta2;
        }
        let std_dev = if n > 1 {
            (m2 / (n as f64)).sqrt()
        } else {
            0.0
        };
        let inv_std = if std_dev > 1e-6 { 1.0 / std_dev } else { 0.0 };
        let sign = if sig.positive { 1.0 } else { -1.0 };

        for (acc, &s) in acc_log.iter_mut().zip(raw.iter()) {
            let z = sign * (s - mean) * inv_std;
            *acc += log_sigmoid(z);
        }
    }

    let inv_signals = 1.0 / (signals.len() as f64);
    let mut scored: Vec<(PointId, f32)> = candidates
        .iter()
        .zip(acc_log.iter())
        .map(|((id, _), &ls)| (*id, (ls * inv_signals).exp() as f32))
        .collect();
    scored.sort_unstable_by(|a, b| {
        b.1.total_cmp(&a.1)
            .then_with(|| id_to_u64(a.0).cmp(&id_to_u64(b.0)))
    });
    scored
}

struct DedupMember {
    id: PointId,
    score: f32,
    payload: Option<Payload>,
}

struct DedupGroup {
    id: PointId,
    score: f32,
    vec: Vec<f32>,
    payload: Option<Payload>,
    dups: Vec<DedupMember>,
}

fn serialize_dedup_groups(
    groups: Vec<DedupGroup>,
    next: Option<u64>,
    more: Option<bool>,
) -> Result<Vec<u8>, String> {
    let total_pts: usize = groups.iter().map(|g| 1 + g.dups.len()).sum();
    let mut buf = Vec::with_capacity(32 + total_pts * 128);
    buf.extend_from_slice(b"{\"points\":[");
    for (i, g) in groups.into_iter().enumerate() {
        if i > 0 {
            buf.push(b',');
        }
        let _ = write!(buf, "{{\"id\":{},\"s\":", id_to_u64(g.id));
        serde_json::to_writer(&mut buf, &g.score).map_err(err)?;
        buf.extend_from_slice(b",\"p\":");
        write_payload_json(&mut buf, g.payload)?;
        if !g.dups.is_empty() {
            buf.extend_from_slice(b",\"d\":[");
            for (j, dup) in g.dups.into_iter().enumerate() {
                if j > 0 {
                    buf.push(b',');
                }
                let _ = write!(buf, "{{\"id\":{},\"s\":", id_to_u64(dup.id));
                serde_json::to_writer(&mut buf, &dup.score).map_err(err)?;
                buf.extend_from_slice(b",\"p\":");
                write_payload_json(&mut buf, dup.payload)?;
                buf.push(b'}');
            }
            buf.push(b']');
        }
        buf.push(b'}');
    }
    buf.push(b']');
    if let Some(n) = next {
        let _ = write!(buf, ",\"next\":{n}");
    }
    if let Some(m) = more {
        let _ = write!(buf, ",\"more\":{m}");
    }
    buf.push(b'}');
    Ok(buf)
}

#[allow(clippy::too_many_arguments)]
fn query_single_dedup(
    shard: &EdgeShard,
    qvec: Vec<f32>,
    limit: usize,
    offset: usize,
    threshold: Option<f32>,
    filter: Option<Filter>,
    payload_sel: WithPayloadInterface,
    dedup_threshold: f64,
) -> Result<Vec<u8>, String> {
    if limit == 0 {
        return Ok(br#"{"points":[],"more":false}"#.to_vec());
    }
    let max_raw = limit.saturating_mul(6).max(500);
    let chunk_size = limit.saturating_mul(2).max(64).min(max_raw);
    let mut groups: Vec<DedupGroup> = Vec::with_capacity(limit);
    let mut consumed: usize = 0;
    let mut raw_offset: usize = offset;
    let mut stopped_early = false;
    let mut db_exhausted = false;

    while consumed < max_raw {
        let want = chunk_size.min(max_raw - consumed);
        let mut b = QueryRequestBuilder::new(want)
            .offset(raw_offset)
            .query(ScoringQuery::Vector(QueryEnum::Nearest(
                NamedQuery::default_dense(qvec.clone()),
            )))
            .with_payload(payload_sel.clone())
            .with_vector(WithVector::Bool(true))
            .params(SearchParams {
                exact: true,
                ..Default::default()
            });
        if let Some(t) = threshold {
            b = b.score_threshold(t);
        }
        if let Some(ref f) = filter {
            b = b.filter(f.clone());
        }
        let batch = shard.query(b.build()).map_err(err)?;
        let batch_len = batch.len();
        if batch_len == 0 {
            db_exhausted = true;
            break;
        }
        for pt in batch {
            let mut vec_opt = extract_dense_vector(pt.vector);
            let matched = if let Some(ref mut v) = vec_opt
                && l2_normalize(v)
            {
                groups
                    .iter()
                    .rposition(|g| !g.vec.is_empty() && dot_f32(v, &g.vec) >= dedup_threshold)
            } else {
                vec_opt = None;
                None
            };

            if let Some(gi) = matched {
                groups[gi].dups.push(DedupMember {
                    id: pt.id,
                    score: pt.score,
                    payload: pt.payload,
                });
                consumed += 1;
            } else if groups.len() >= limit {
                stopped_early = true;
                break;
            } else {
                groups.push(DedupGroup {
                    id: pt.id,
                    score: pt.score,
                    vec: vec_opt.unwrap_or_default(),
                    payload: pt.payload,
                    dups: Vec::new(),
                });
                consumed += 1;
            }
        }
        if stopped_early {
            break;
        }
        if batch_len < want {
            db_exhausted = true;
            break;
        }
        raw_offset = raw_offset.saturating_add(batch_len);
    }

    let next_offset = offset.saturating_add(consumed);
    let has_more = stopped_early || !db_exhausted;
    serialize_dedup_groups(groups, Some(next_offset as u64), Some(has_more))
}

fn serialize_scored_points(
    points: impl IntoIterator<Item = (PointId, f32, Option<Payload>)>,
    cap_hint: usize,
) -> Result<Vec<u8>, String> {
    let mut buf = Vec::with_capacity(16 + cap_hint * 128);
    buf.extend_from_slice(b"{\"points\":[");
    for (i, (id, score, payload)) in points.into_iter().enumerate() {
        if i > 0 {
            buf.push(b',');
        }
        let _ = write!(buf, "{{\"id\":{},\"s\":", id_to_u64(id));
        serde_json::to_writer(&mut buf, &score).map_err(err)?;
        buf.extend_from_slice(b",\"p\":");
        write_payload_json(&mut buf, payload)?;
        buf.push(b'}');
    }
    buf.extend_from_slice(b"]}");
    Ok(buf)
}

/// request: { "limit", "offset", "threshold", "filter", "fields": [..], "id": u64 (query by stored point),
///            "tag_refs": [..], "not_tag_refs": [..] }
/// vector/dim: optional query vector (can be combined with "id", "tag_refs", and "not_tag_refs").
///
/// # Safety
///
/// `q` must be null or valid; when `dim > 0` and `vector` is non-null, `vector` must point to `dim` `f32`s; `name`/`request`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_query(
    q: *mut UsyQdrant,
    name: UsyStr,
    vector: *const f32,
    dim: usize,
    request: UsyStr,
    out: *mut UsyBuf,
) -> i32 {
    let name = name.as_str();
    let request = request.as_str();
    run_bytes(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let text_vec: Vec<f32> = if dim > 0 {
            unsafe { slice_from(vector, dim) }?.to_vec()
        } else {
            Vec::new()
        };
        let req: Json = serde_json::from_str(request).map_err(err)?;
        let limit = req.get("limit").and_then(|v| v.as_u64()).unwrap_or(100) as usize;
        let offset = req.get("offset").and_then(|v| v.as_u64()).unwrap_or(0) as usize;
        let threshold = req.get("threshold").and_then(|v| v.as_f64()).map(|t| t as f32);
        let dedup_threshold = req
            .get("dedup_threshold")
            .and_then(|v| v.as_f64())
            .filter(|t| t.is_finite() && *t > 0.0 && *t < 1.0);
        let filter = build_filter(req.get("filter"))?;
        let payload_sel = payload_selector(req.get("fields"))?;

        let shard = q.get_or_load_shard(name)?;
        let mut signals: Vec<QuerySignal> = Vec::new();

        if !text_vec.is_empty() {
            let mut v = text_vec;
            if !l2_normalize(&mut v) {
                return Err("query vector is zero or non-finite".into());
            }
            signals.push(QuerySignal {
                vector: v,
                positive: true,
            });
        }

        if let Some(id) = req.get("id").and_then(|v| v.as_u64()) {
            let records = shard
                .retrieve(
                    RetrieveRequestBuilder::new(vec![PointId::NumId(id)])
                        .with_payload(WithPayloadInterface::Bool(false))
                        .with_vector(WithVector::Bool(true))
                        .build(),
                )
                .map_err(err)?;
            let rec = records
                .into_iter()
                .next()
                .ok_or_else(|| "query point not found".to_string())?;
            let mut v = extract_dense_vector(rec.vector)
                .ok_or_else(|| "query point has no dense vector".to_string())?;
            if !l2_normalize(&mut v) {
                return Err("query point vector is zero or non-finite".into());
            }
            signals.push(QuerySignal {
                vector: v,
                positive: true,
            });
        }

        let tag_refs = parse_unique_strings(req.get("tag_refs"));
        let not_tag_refs = parse_unique_strings(req.get("not_tag_refs"));
        if !tag_refs.is_empty() || !not_tag_refs.is_empty() {
            let bg_filter = Filter {
                should: None,
                min_should: None,
                must: None,
                must_not: Some(vec![field_match(
                    F_TAGS,
                    Match::new_any(AnyVariants::Strings(
                        tag_refs
                            .iter()
                            .chain(not_tag_refs.iter())
                            .cloned()
                            .collect(),
                    )),
                )?]),
            };
            let (bg_mean, bg_count) =
                scroll_mean_vector(&shard, Some(bg_filter), BG_MEAN_SAMPLES)?;
            let bg_slice = (!bg_mean.is_empty()).then_some(bg_mean.as_slice());

            let build_tag_signal = |tag: &str, positive: bool| -> Result<QuerySignal, String> {
                let tag_filter = Filter {
                    should: None,
                    min_should: None,
                    must: Some(vec![field_match(
                        F_TAGS,
                        Match::new_value(ValueVariants::String(tag.to_owned())),
                    )?]),
                    must_not: None,
                };
                let (tag_mean, tag_count) =
                    scroll_mean_vector(&shard, Some(tag_filter), MAX_TAG_REF_SAMPLES)?;
                if tag_count == 0 {
                    return Err(format!("No indexed media with tag '{tag}'"));
                }
                let vec = rocchio_vector(&tag_mean, bg_slice, bg_count)?;
                Ok(QuerySignal {
                    vector: vec,
                    positive,
                })
            };

            for tag in &tag_refs {
                signals.push(build_tag_signal(tag, true)?);
            }
            for tag in &not_tag_refs {
                signals.push(build_tag_signal(tag, false)?);
            }
        }

        if signals.is_empty() {
            return Err("no query vector".into());
        }
        let expected_dim = signals[0].vector.len();
        if signals.iter().any(|s| s.vector.len() != expected_dim) {
            return Err("query signal vector dimension mismatch".into());
        }

        // Single-signal fast path: direct exact scan with native pagination.
        if signals.len() == 1 {
            let mut qvec = signals.pop().unwrap();
            if !qvec.positive {
                for x in &mut qvec.vector {
                    *x = -*x;
                }
            }
            if let Some(dt) = dedup_threshold {
                return query_single_dedup(
                    &shard,
                    qvec.vector,
                    limit,
                    offset,
                    threshold,
                    filter,
                    payload_sel,
                    dt,
                );
            }
            let mut b = QueryRequestBuilder::new(limit)
                .offset(offset)
                .query(ScoringQuery::Vector(QueryEnum::Nearest(
                    NamedQuery::default_dense(qvec.vector),
                )))
                .with_payload(payload_sel)
                .with_vector(WithVector::Bool(false))
                .params(SearchParams {
                    exact: true,
                    ..Default::default()
                });
            if let Some(t) = threshold {
                b = b.score_threshold(t);
            }
            if let Some(f) = filter {
                b = b.filter(f);
            }
            let res = shard.query(b.build()).map_err(err)?;
            let n = res.len();
            return serialize_scored_points(
                res.into_iter().map(|p| (p.id, p.score, p.payload)),
                n,
            );
        }

        if limit == 0 {
            return Ok(br#"{"points":[]}"#.to_vec());
        }

        // Multi-signal path: batched prefetch over positive signals (or negated negative signals
        // if no positive signals exist), then exact z-score soft-AND fusion over the union.
        let needed = offset.saturating_add(limit);
        let pool_per_signal = needed.saturating_mul(4).max(MIN_FUSION_POOL);
        let has_positive = signals.iter().any(|s| s.positive);

        let mut prefetch_queries = Vec::new();
        for sig in &signals {
            if has_positive && !sig.positive {
                continue;
            }
            let qvec = if sig.positive {
                sig.vector.clone()
            } else {
                sig.vector.iter().map(|&x| -x).collect()
            };
            let mut b = QueryRequestBuilder::new(pool_per_signal)
                .query(ScoringQuery::Vector(QueryEnum::Nearest(
                    NamedQuery::default_dense(qvec),
                )))
                .with_payload(WithPayloadInterface::Bool(false))
                .with_vector(WithVector::Bool(true))
                .params(SearchParams {
                    exact: true,
                    ..Default::default()
                });
            if let Some(ref f) = filter {
                b = b.filter(f.clone());
            }
            prefetch_queries.push(b.build());
        }

        let batch_results = shard
            .query_batch(QueryBatchRequest::new(prefetch_queries))
            .map_err(err)?;

        let mut seen_ids: HashSet<PointId> = HashSet::new();
        let mut candidates: Vec<(PointId, Vec<f32>)> = Vec::new();
        for list in batch_results {
            for pt in list {
                if !seen_ids.insert(pt.id) {
                    continue;
                }
                let Some(mut v) = extract_dense_vector(pt.vector) else {
                    continue;
                };
                if v.len() == expected_dim && l2_normalize(&mut v) {
                    candidates.push((pt.id, v));
                }
            }
        }

        if candidates.is_empty() {
            return Ok(br#"{"points":[]}"#.to_vec());
        }

        let mut scored = fuse_signals(&candidates, &signals);
        if let Some(t) = threshold {
            scored.retain(|(_, s)| *s >= t);
        }
        if offset >= scored.len() {
            return Ok(br#"{"points":[],"more":false}"#.to_vec());
        }

        if let Some(dt) = dedup_threshold {
            let vec_by_id: HashMap<PointId, &[f32]> = candidates
                .iter()
                .map(|(id, v)| (*id, v.as_slice()))
                .collect();
            let mut groups: Vec<DedupGroup> = Vec::with_capacity(limit);
            let mut consumed: usize = 0;
            let mut stopped_early = false;
            for &(id, score) in &scored[offset..] {
                let cand_vec = vec_by_id.get(&id).copied();
                let matched = cand_vec.and_then(|v| {
                    groups
                        .iter()
                        .rposition(|g| !g.vec.is_empty() && dot_f32(v, &g.vec) >= dt)
                });
                if let Some(gi) = matched {
                    groups[gi].dups.push(DedupMember {
                        id,
                        score,
                        payload: None,
                    });
                    consumed += 1;
                } else if groups.len() >= limit {
                    stopped_early = true;
                    break;
                } else {
                    groups.push(DedupGroup {
                        id,
                        score,
                        vec: cand_vec.map(|v| v.to_vec()).unwrap_or_default(),
                        payload: None,
                        dups: Vec::new(),
                    });
                    consumed += 1;
                }
            }

            let mut page_ids: Vec<PointId> = Vec::with_capacity(consumed);
            for g in &groups {
                page_ids.push(g.id);
                for dup in &g.dups {
                    page_ids.push(dup.id);
                }
            }
            let records = shard
                .retrieve(
                    RetrieveRequestBuilder::new(page_ids)
                        .with_payload(payload_sel)
                        .with_vector(WithVector::Bool(false))
                        .build(),
                )
                .map_err(err)?;
            let mut payload_map: HashMap<PointId, Option<Payload>> =
                HashMap::with_capacity(records.len());
            for rec in records {
                payload_map.insert(rec.id, rec.payload);
            }
            for g in &mut groups {
                g.payload = payload_map.remove(&g.id).flatten();
                for dup in &mut g.dups {
                    dup.payload = payload_map.remove(&dup.id).flatten();
                }
            }
            let next_offset = offset.saturating_add(consumed);
            let has_more = stopped_early || next_offset < scored.len();
            return serialize_dedup_groups(groups, Some(next_offset as u64), Some(has_more));
        }

        let end = offset.saturating_add(limit).min(scored.len());
        let page = &scored[offset..end];

        let page_ids: Vec<PointId> = page.iter().map(|(id, _)| *id).collect();
        let records = shard
            .retrieve(
                RetrieveRequestBuilder::new(page_ids)
                    .with_payload(payload_sel)
                    .with_vector(WithVector::Bool(false))
                    .build(),
            )
            .map_err(err)?;
        let mut payload_map: HashMap<PointId, Option<Payload>> =
            HashMap::with_capacity(records.len());
        for rec in records {
            payload_map.insert(rec.id, rec.payload);
        }

        serialize_scored_points(
            page.iter()
                .map(|&(id, score)| (id, score, payload_map.remove(&id).flatten())),
            page.len(),
        )
    })
}

/// request: { "limit", "filter", "fields", "offset": u64 id cursor, "order_mtime": bool }
///
/// # Safety
///
/// `q` must be null or valid; `name`/`request`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_scroll(
    q: *mut UsyQdrant,
    name: UsyStr,
    request: UsyStr,
    out: *mut UsyBuf,
) -> i32 {
    let name = name.as_str();
    let request = request.as_str();
    run_bytes(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let req: Json = serde_json::from_str(request).map_err(err)?;
        let limit = req.get("limit").and_then(|v| v.as_u64()).unwrap_or(100) as usize;
        let mut b = ScrollRequestBuilder::new()
            .limit(limit)
            .with_payload(payload_selector(req.get("fields"))?)
            .with_vector(WithVector::Bool(false));
        if let Some(f) = build_filter(req.get("filter"))? {
            b = b.filter(f);
        }
        if req
            .get("order_mtime")
            .and_then(|v| v.as_bool())
            .unwrap_or(false)
        {
            b = b.order_by(OrderByInterface::Struct(OrderBy {
                key: json_path(F_MTIME)?,
                direction: Some(Direction::Desc),
                start_from: None,
            }));
        } else if let Some(off) = req.get("offset").and_then(|v| v.as_u64()) {
            b = b.offset(PointId::NumId(off));
        }
        let shard = q.get_or_load_shard(name)?;
        let (records, next_id) = shard.scroll(b.build()).map_err(err)?;
        let mut buf = Vec::with_capacity(32 + records.len() * 128);
        buf.extend_from_slice(b"{\"points\":[");
        for (i, p) in records.into_iter().enumerate() {
            if i > 0 {
                buf.push(b',');
            }
            let _ = write!(buf, "{{\"id\":{},\"p\":", id_to_u64(p.id));
            write_payload_json(&mut buf, p.payload)?;
            buf.push(b'}');
        }
        match next_id.map(id_to_u64) {
            Some(n) => {
                let _ = write!(buf, "],\"next\":{n}}}");
            }
            None => buf.extend_from_slice(b"],\"next\":null}"),
        }
        Ok(buf)
    })
}

/// request: { "fields": [..] }
///
/// # Safety
///
/// `q` must be null or valid; when `count > 0`, `ids` must point to `count` readable `u64`s; `name`/`request`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_retrieve(
    q: *mut UsyQdrant,
    name: UsyStr,
    ids: *const u64,
    count: usize,
    request: UsyStr,
    out: *mut UsyBuf,
) -> i32 {
    let name = name.as_str();
    let request = request.as_str();
    run_bytes(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let ids: Vec<PointId> = unsafe { slice_from(ids, count) }?
            .iter()
            .map(|&i| PointId::NumId(i))
            .collect();
        if ids.is_empty() {
            return Ok(br#"{"points":[]}"#.to_vec());
        }
        let req: Json = if request.is_empty() {
            Json::Null
        } else {
            serde_json::from_str(request).map_err(err)?
        };
        let shard = q.get_or_load_shard(name)?;
        let records = shard
            .retrieve(
                RetrieveRequestBuilder::new(ids)
                    .with_payload(payload_selector(req.get("fields"))?)
                    .with_vector(WithVector::Bool(false))
                    .build(),
            )
            .map_err(err)?;
        let mut buf = Vec::with_capacity(16 + records.len() * 128);
        buf.extend_from_slice(b"{\"points\":[");
        for (i, p) in records.into_iter().enumerate() {
            if i > 0 {
                buf.push(b',');
            }
            let _ = write!(buf, "{{\"id\":{},\"p\":", id_to_u64(p.id));
            write_payload_json(&mut buf, p.payload)?;
            buf.push(b'}');
        }
        buf.extend_from_slice(b"]}");
        Ok(buf)
    })
}

/// Merges `payload` (JSON object) into the given points.
///
/// # Safety
///
/// `q` must be null or valid; when `count > 0`, `ids` must point to `count` readable `u64`s; `name`/`payload`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_set_payload(
    q: *mut UsyQdrant,
    name: UsyStr,
    ids: *const u64,
    count: usize,
    payload: UsyStr,
    out: *mut UsyBuf,
) -> i32 {
    let name = name.as_str();
    let payload = payload.as_str();
    run(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let ids: Vec<PointId> = unsafe { slice_from(ids, count) }?
            .iter()
            .map(|&i| PointId::NumId(i))
            .collect();
        if ids.is_empty() {
            return Ok("ok".to_owned());
        }
        let p: Json = serde_json::from_str(payload).map_err(err)?;
        let Json::Object(map) = p else {
            return Err("payload must be a JSON object".into());
        };
        let shard = q.get_or_load_shard(name)?;
        shard
            .update(UpdateOperation::PayloadOperation(PayloadOps::SetPayload(
                SetPayloadOp {
                    payload: Payload(map.into_iter().collect()),
                    points: Some(ids),
                    filter: None,
                    key: None,
                },
            )))
            .map_err(err)?;
        Ok("ok".to_owned())
    })
}

/// Deletes points with the given `ids` from `name`.
///
/// # Safety
///
/// `q` must be null or valid; when `count > 0`, `ids` must point to `count` readable `u64`s; `name`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_delete(
    q: *mut UsyQdrant,
    name: UsyStr,
    ids: *const u64,
    count: usize,
    out: *mut UsyBuf,
) -> i32 {
    let name = name.as_str();
    run(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let ids: Vec<PointId> = unsafe { slice_from(ids, count) }?
            .iter()
            .map(|&i| PointId::NumId(i))
            .collect();
        if ids.is_empty() {
            return Ok("ok".to_owned());
        }
        let shard = q.get_or_load_shard(name)?;
        shard
            .update(UpdateOperation::PointOperation(
                PointOperations::DeletePoints { ids },
            ))
            .map_err(err)?;
        Ok("ok".to_owned())
    })
}

/// Drops collection `name` if it exists.
///
/// # Safety
///
/// `q` must be null or valid; `name`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_drop_collection(
    q: *mut UsyQdrant,
    name: UsyStr,
    out: *mut UsyBuf,
) -> i32 {
    let name = name.as_str();
    run(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let (key, dir) = q.resolve_collection(name)?;
        {
            let mut shards = q
                .shards
                .lock()
                .map_err(|_| "shard lock poisoned".to_string())?;
            if let Some(shard) = shards.remove(&key) {
                drop(shard);
            }
            if dir.exists() {
                fs::remove_dir_all(&dir).map_err(err)?;
            }
        }
        Ok("dropped".to_owned())
    })
}

fn dir_bytes(root: &Path) -> u64 {
    let mut total: u64 = 0;
    let mut stack = vec![root.to_path_buf()];
    while let Some(dir) = stack.pop() {
        let Ok(entries) = fs::read_dir(&dir) else {
            continue;
        };
        for entry in entries.flatten() {
            let Ok(ft) = entry.file_type() else {
                continue;
            };
            if ft.is_symlink() {
                continue;
            }
            if ft.is_dir() {
                stack.push(entry.path());
            } else if ft.is_file()
                && let Ok(meta) = entry.metadata()
            {
                total = total.saturating_add(meta.len());
            }
        }
    }
    total
}

fn cmp_case_insensitive(a: &str, b: &str) -> std::cmp::Ordering {
    let la = a.chars().flat_map(char::to_lowercase);
    let lb = b.chars().flat_map(char::to_lowercase);
    la.cmp(lb).then_with(|| a.cmp(b))
}

/// Lists Qdrant Edge collections on disk with exact point count and disk usage:
/// `[{ "name": string, "count": u64 | null, "bytes": u64 }]`.
///
/// # Safety
///
/// `q` must be null or valid; `out` must be null or uniquely writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_list_collections(q: *mut UsyQdrant, out: *mut UsyBuf) -> i32 {
    run_bytes(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let mut entries: Vec<(String, PathBuf)> = Vec::new();
        let read = fs::read_dir(&q.root).map_err(err)?;
        for item in read.flatten() {
            let Ok(ft) = item.file_type() else {
                continue;
            };
            if !ft.is_dir() || ft.is_symlink() {
                continue;
            }
            let path = item.path();
            if !shard_exists_on_disk(&path) {
                continue;
            }
            let name = item.file_name().to_string_lossy().into_owned();
            if name.is_empty() || name == "." || name == ".." {
                continue;
            }
            entries.push((name, path));
        }
        entries.sort_by(|a, b| cmp_case_insensitive(&a.0, &b.0));

        let mut buf = Vec::with_capacity(16 + entries.len() * 64);
        buf.push(b'[');
        for (i, (name, path)) in entries.iter().enumerate() {
            let bytes = dir_bytes(path);
            let count = {
                let shards = q
                    .shards
                    .lock()
                    .map_err(|_| "shard lock poisoned".to_string())?;
                if let Some(shard) = shards.get(name) {
                    shard
                        .count(CountRequestBuilder::new().exact(true).build())
                        .ok()
                } else if let Ok(shard) = EdgeShard::load(path, None) {
                    shard
                        .count(CountRequestBuilder::new().exact(true).build())
                        .ok()
                } else {
                    None
                }
            };
            if i > 0 {
                buf.push(b',');
            }
            buf.extend_from_slice(b"{\"name\":");
            serde_json::to_writer(&mut buf, name).map_err(err)?;
            match count {
                Some(c) => {
                    let _ = write!(buf, ",\"count\":{c},\"bytes\":{bytes}}}");
                }
                None => {
                    let _ = write!(buf, ",\"count\":null,\"bytes\":{bytes}}}");
                }
            }
        }
        buf.push(b']');
        Ok(buf)
    })
}

/// Exact count; result is the number as a string. Missing collection counts as 0.
///
/// # Safety
///
/// `q` must be null or valid; `name`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_count(q: *mut UsyQdrant, name: UsyStr, out: *mut UsyBuf) -> i32 {
    let name = name.as_str();
    run(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let dir = q.collection_dir(name)?;
        if !shard_exists_on_disk(&dir) {
            return Ok("0".to_owned());
        }
        let shard = q.get_or_load_shard(name)?;
        let count = shard
            .count(CountRequestBuilder::new().exact(true).build())
            .map_err(err)?;
        Ok(count.to_string())
    })
}

/// Tag facet counts: [{ "v": tag, "c": count }]
///
/// # Safety
///
/// `q` must be null or valid; `name`/`out` must be valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_qd_facet_tags(
    q: *mut UsyQdrant,
    name: UsyStr,
    limit: u64,
    out: *mut UsyBuf,
) -> i32 {
    let name = name.as_str();
    run_bytes(out, || {
        let q = unsafe { qdrant_ref(q) }?;
        let dir = q.collection_dir(name)?;
        if !shard_exists_on_disk(&dir) {
            return Ok(b"[]".to_vec());
        }
        let shard = q.get_or_load_shard(name)?;
        let res = shard
            .facet(
                FacetRequestBuilder::new(json_path(F_TAGS)?)
                    .limit(limit as usize)
                    .exact(true)
                    .build(),
            )
            .map_err(err)?;
        let mut buf = Vec::with_capacity(8 + res.hits.len() * 32);
        buf.push(b'[');
        let mut first = true;
        for h in res.hits {
            if let FacetValue::Keyword(s) = h.value {
                if !first {
                    buf.push(b',');
                }
                first = false;
                buf.extend_from_slice(b"{\"v\":");
                serde_json::to_writer(&mut buf, &s).map_err(err)?;
                let _ = write!(buf, ",\"c\":{}}}", h.count);
            }
        }
        buf.push(b']');
        Ok(buf)
    })
}

// ---------------------------------------------------------------------------------------------
// Tokenizer
// ---------------------------------------------------------------------------------------------

pub struct UsyTokenizer {
    tok: Tokenizer,
    encode_opts: EncodeOptions,
    ctx: usize,
    pad_to_max: bool,
}

/// Loads a HuggingFace tokenizer JSON file and configures truncation to `max_length`.
/// When `pad_to_max` is true, pads sequences to fixed length `max_length` with `pad_id = 0`;
/// otherwise disables padding so `usy_tok_encode` returns the actual token count (`<= max_length`).
///
/// # Safety
///
/// `path` (when non-empty) must point to readable bytes; `out` must be null or uniquely writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_tok_load_ex(
    path: UsyStr,
    max_length: usize,
    pad_to_max: bool,
    out: *mut UsyBuf,
) -> *mut UsyTokenizer {
    if max_length == 0 {
        unsafe { write_out(out, "max_length must be > 0".into()) };
        return ptr::null_mut();
    }
    let tok = match tokenizers::from_file(path.as_str()) {
        Ok(t) => t,
        Err(e) => {
            unsafe { write_out(out, e.to_string()) };
            return ptr::null_mut();
        }
    };
    let encode_opts = EncodeOptions::default().with_truncation(TruncationParams::new(max_length));
    let encode_opts = if pad_to_max {
        encode_opts.with_padding(PaddingParams::fixed(max_length).with_pad_id(0))
    } else {
        encode_opts.without_padding()
    };
    Box::into_raw(Box::new(UsyTokenizer {
        tok,
        encode_opts,
        ctx: max_length,
        pad_to_max,
    }))
}

/// Loads a HuggingFace tokenizer JSON file and configures fixed truncation/padding to `context_length`.
///
/// # Safety
///
/// `path` (when non-empty) must point to readable bytes; `out` must be null or uniquely writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_tok_load(
    path: UsyStr,
    context_length: usize,
    out: *mut UsyBuf,
) -> *mut UsyTokenizer {
    unsafe { usy_tok_load_ex(path, context_length, true, out) }
}

/// Frees a `UsyTokenizer` handle returned by `usy_tok_load` / `usy_tok_load_ex`.
///
/// # Safety
///
/// `t` must be null or a live pointer returned by `usy_tok_load` / `usy_tok_load_ex` not yet freed or used concurrently.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_tok_free(t: *mut UsyTokenizer) {
    if !t.is_null() {
        drop(unsafe { Box::from_raw(t) });
    }
}

/// Encodes `text` into `ids` (which must hold at least `max_length` elements).
/// For fixed-padding tokenizers, writes and returns `max_length`.
/// For dynamic-length tokenizers (`pad_to_max == false`), writes and returns the actual token count (`1..=max_length`).
/// Returns 0 on failure.
///
/// # Safety
///
/// `t` must be null or valid; `text` must be valid; `ids` must be null or point to `max_length` writable `i64` elements.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn usy_tok_encode(
    t: *mut UsyTokenizer,
    text: UsyStr,
    ids: *mut i64,
) -> usize {
    if t.is_null() || ids.is_null() {
        return 0;
    }
    let t = unsafe { &*t };
    if t.ctx == 0 {
        return 0;
    }
    let Ok(encodings) = t.tok.encode(text.as_str(), &t.encode_opts).wait() else {
        return 0;
    };
    let Some(enc) = encodings.first() else {
        return 0;
    };
    let enc_ids = enc.ids();
    if t.pad_to_max {
        // Zero via raw pointer before creating `&mut [i64]` so uninitialized C++ stack buffers are sound.
        unsafe { ptr::write_bytes(ids, 0, t.ctx) };
        let out = unsafe { slice::from_raw_parts_mut(ids, t.ctx) };
        for (o, &i) in out.iter_mut().zip(enc_ids) {
            *o = i as i64;
        }
        return t.ctx;
    }
    let n = enc_ids.len().min(t.ctx);
    if n == 0 {
        return 0;
    }
    for (idx, &tok_id) in enc_ids.iter().take(n).enumerate() {
        unsafe { ids.add(idx).write(tok_id as i64) };
    }
    n
}

#[unsafe(no_mangle)]
pub extern "C" fn usy_buf_empty() -> UsyBuf {
    UsyBuf::empty()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn null_qdrant_and_empty_slices_fail_safely() {
        let empty = || UsyStr {
            ptr: ptr::null(),
            len: 0,
        };
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_flush(ptr::null_mut(), empty(), &mut buf) },
            1
        );
        unsafe { usy_buf_free(buf) };

        let mut buf2 = usy_buf_empty();
        assert_eq!(
            unsafe {
                usy_qd_retrieve(ptr::null_mut(), empty(), ptr::null(), 0, empty(), &mut buf2)
            },
            1
        );
        unsafe { usy_buf_free(buf2) };

        let mut buf3 = usy_buf_empty();
        assert_eq!(
            unsafe {
                usy_qd_upsert(
                    ptr::null_mut(),
                    empty(),
                    ptr::null(),
                    usize::MAX,
                    ptr::null(),
                    4,
                    empty(),
                    &mut buf3,
                )
            },
            1
        );
        unsafe { usy_buf_free(buf3) };

        assert_eq!(
            unsafe { slice_from::<u64>(ptr::null(), 0).unwrap().len() },
            0
        );
        assert!(unsafe { slice_from::<u64>(ptr::null(), 2) }.is_err());
        assert_eq!(
            unsafe { usy_tok_encode(ptr::null_mut(), empty(), ptr::null_mut()) },
            0
        );
    }

    #[test]
    fn edge_shard_roundtrip_crud_query_scroll_facet() {
        let root = std::env::temp_dir().join(format!("usyseek_edge_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let root_str = root.to_string_lossy().into_owned();
        let ustr = |s: &str| UsyStr {
            ptr: s.as_ptr(),
            len: s.len(),
        };

        let mut buf = usy_buf_empty();
        let q = unsafe { usy_qd_open(ustr(&root_str), &mut buf) };
        unsafe { usy_buf_free(buf) };
        assert!(!q.is_null());

        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_ensure_collection(q, ustr("test_model"), 0, &mut buf) },
            2
        );
        unsafe { usy_buf_free(buf) };

        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_ensure_collection(q, ustr("test_model"), 4, &mut buf) },
            0
        );
        unsafe { usy_buf_free(buf) };

        let ids = [10u64, 20u64];
        let vecs = [1.0f32, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0];
        let payloads = r#"[{"p":"C:/a.jpg","n":"alpha_cat.jpg","k":0,"m":100,"s":10,"w":1,"h":1,"d":0,"t":["fav"],"a":["C:"]},{"p":"C:/b.mp4","n":"beta_dog.mp4","k":1,"m":200,"s":20,"w":1,"h":1,"d":500,"t":["fav","clip"],"a":["C:"]}]"#;
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe {
                usy_qd_upsert(
                    q,
                    ustr("test_model"),
                    ids.as_ptr(),
                    2,
                    vecs.as_ptr(),
                    4,
                    ustr(payloads),
                    &mut buf,
                )
            },
            0
        );
        unsafe { usy_buf_free(buf) };

        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_optimize(q, ustr("test_model"), &mut buf) },
            0
        );
        unsafe { usy_buf_free(buf) };

        let mut buf = usy_buf_empty();
        assert_eq!(unsafe { usy_qd_count(q, ustr("test_model"), &mut buf) }, 0);
        let cnt = unsafe {
            std::str::from_utf8(slice::from_raw_parts(buf.ptr, buf.len))
                .unwrap()
                .to_owned()
        };
        unsafe { usy_buf_free(buf) };
        assert_eq!(cnt, "2");

        // Query by vector + prefix name filter
        let qvec = [0.9f32, 0.1, 0.0, 0.0];
        let qreq = r#"{"limit":10,"offset":0,"filter":{"names":["alpha"]},"fields":["p","n","t"]}"#;
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe {
                usy_qd_query(
                    q,
                    ustr("test_model"),
                    qvec.as_ptr(),
                    4,
                    ustr(qreq),
                    &mut buf,
                )
            },
            0
        );
        let qjson: Json =
            serde_json::from_slice(unsafe { slice::from_raw_parts(buf.ptr, buf.len) }).unwrap();
        unsafe { usy_buf_free(buf) };
        assert_eq!(qjson["points"].as_array().unwrap().len(), 1);
        assert_eq!(qjson["points"][0]["id"], 10);

        // Query by stored point ID
        let idreq = r#"{"limit":10,"offset":0,"id":20,"fields":["p"]}"#;
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_query(q, ustr("test_model"), ptr::null(), 0, ustr(idreq), &mut buf) },
            0
        );
        let idjson: Json =
            serde_json::from_slice(unsafe { slice::from_raw_parts(buf.ptr, buf.len) }).unwrap();
        unsafe { usy_buf_free(buf) };
        assert_eq!(idjson["points"][0]["id"], 20);

        // Scroll ordered by mtime desc
        let sreq = r#"{"limit":10,"order_mtime":true,"fields":["m"]}"#;
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_scroll(q, ustr("test_model"), ustr(sreq), &mut buf) },
            0
        );
        let sjson: Json =
            serde_json::from_slice(unsafe { slice::from_raw_parts(buf.ptr, buf.len) }).unwrap();
        unsafe { usy_buf_free(buf) };
        assert_eq!(sjson["points"][0]["id"], 20);
        assert_eq!(sjson["points"][1]["id"], 10);

        // Facet tags
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_facet_tags(q, ustr("test_model"), 100, &mut buf) },
            0
        );
        let fjson: Json =
            serde_json::from_slice(unsafe { slice::from_raw_parts(buf.ptr, buf.len) }).unwrap();
        unsafe { usy_buf_free(buf) };
        assert_eq!(fjson.as_array().unwrap().len(), 2);

        // Close and reopen to verify persistence + lock release
        let mut buf = usy_buf_empty();
        assert_eq!(unsafe { usy_qd_close_all(q, &mut buf) }, 0);
        unsafe { usy_buf_free(buf) };
        unsafe { usy_qd_free(q) };

        let mut buf = usy_buf_empty();
        let q2 = unsafe { usy_qd_open(ustr(&root_str), &mut buf) };
        unsafe { usy_buf_free(buf) };
        assert!(!q2.is_null());

        let mut buf = usy_buf_empty();
        assert_eq!(unsafe { usy_qd_count(q2, ustr("test_model"), &mut buf) }, 0);
        let cnt2 = unsafe {
            std::str::from_utf8(slice::from_raw_parts(buf.ptr, buf.len))
                .unwrap()
                .to_owned()
        };
        unsafe { usy_buf_free(buf) };
        assert_eq!(cnt2, "2");

        // Second collection for list_collections test
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_ensure_collection(q2, ustr("alpha_model"), 4, &mut buf) },
            0
        );
        unsafe { usy_buf_free(buf) };

        let mut buf = usy_buf_empty();
        assert_eq!(unsafe { usy_qd_list_collections(q2, &mut buf) }, 0);
        let cols: Json =
            serde_json::from_slice(unsafe { slice::from_raw_parts(buf.ptr, buf.len) }).unwrap();
        unsafe { usy_buf_free(buf) };
        let arr = cols.as_array().unwrap();
        assert_eq!(arr.len(), 2);
        assert_eq!(arr[0]["name"], "alpha_model");
        assert_eq!(arr[0]["count"], 0);
        assert!(arr[0]["bytes"].as_u64().unwrap() > 0);
        assert_eq!(arr[1]["name"], "test_model");
        assert_eq!(arr[1]["count"], 2);
        assert!(arr[1]["bytes"].as_u64().unwrap() > 0);

        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_drop_collection(q2, ustr("alpha_model"), &mut buf) },
            0
        );
        unsafe { usy_buf_free(buf) };

        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_drop_collection(q2, ustr("test_model"), &mut buf) },
            0
        );
        unsafe { usy_buf_free(buf) };
        unsafe { usy_qd_free(q2) };
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn sanitized_collection_name_and_invalid_inputs() {
        let root =
            std::env::temp_dir().join(format!("usyseek_sanitized_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let root_str = root.to_string_lossy().into_owned();
        let ustr = |s: &str| UsyStr {
            ptr: s.as_ptr(),
            len: s.len(),
        };

        let mut buf = usy_buf_empty();
        let q = unsafe { usy_qd_open(ustr(&root_str), &mut buf) };
        unsafe { usy_buf_free(buf) };
        assert!(!q.is_null());

        let coll = "org/model:v1";
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_ensure_collection(q, ustr(coll), 4, &mut buf) },
            0
        );
        unsafe { usy_buf_free(buf) };

        let ids = [1u64];
        let vecs = [1.0f32, 0.0, 0.0, 0.0];
        let payloads = r#"[{"p":"C:/a.jpg"}]"#;
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe {
                usy_qd_upsert(
                    q,
                    ustr(coll),
                    ids.as_ptr(),
                    1,
                    vecs.as_ptr(),
                    4,
                    ustr(payloads),
                    &mut buf,
                )
            },
            0
        );
        unsafe { usy_buf_free(buf) };

        // Query with non-zero dim and null pointer should return error
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe {
                usy_qd_query(
                    q,
                    ustr(coll),
                    ptr::null(),
                    4,
                    ustr(r#"{"limit":1}"#),
                    &mut buf,
                )
            },
            1
        );
        unsafe { usy_buf_free(buf) };

        // Retrieve with malformed non-empty JSON should return error
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_retrieve(q, ustr(coll), ids.as_ptr(), 1, ustr("{bad"), &mut buf) },
            1
        );
        unsafe { usy_buf_free(buf) };

        // list_collections should resolve the cached open shard via its sanitized name
        let mut buf = usy_buf_empty();
        assert_eq!(unsafe { usy_qd_list_collections(q, &mut buf) }, 0);
        let cols: Json =
            serde_json::from_slice(unsafe { slice::from_raw_parts(buf.ptr, buf.len) }).unwrap();
        unsafe { usy_buf_free(buf) };
        let arr = cols.as_array().unwrap();
        assert_eq!(arr.len(), 1);
        assert_eq!(arr[0]["name"], "org_model_v1");
        assert_eq!(arr[0]["count"], 1);

        let mut buf = usy_buf_empty();
        assert_eq!(unsafe { usy_qd_flush(q, ustr(coll), &mut buf) }, 0);
        unsafe { usy_buf_free(buf) };

        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_drop_collection(q, ustr(coll), &mut buf) },
            0
        );
        unsafe { usy_buf_free(buf) };

        unsafe { usy_qd_free(q) };
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn rocchio_removes_shared_background_and_handles_edge_cases() {
        // Shared library background component in dim 3:
        // dogs = [0.6, 0, 0, 0.8], cats = [0, 0.6, 0, 0.8], birds = [0, 0, 0.6, 0.8]
        let tag_mean = [0.6f32, 0.0, 0.0, 0.8];
        let bg_mean = [0.0f32, 0.3, 0.3, 0.8];

        let raw_centroid = rocchio_vector(&tag_mean, None, 0).unwrap();
        let rocchio = rocchio_vector(&tag_mean, Some(&bg_mean), 32).unwrap();

        let dog = [0.6f32, 0.0, 0.0, 0.8];
        let cat = [0.0f32, 0.6, 0.0, 0.8];

        let raw_gap = dot_f32(&raw_centroid, &dog) - dot_f32(&raw_centroid, &cat);
        let rocchio_gap = dot_f32(&rocchio, &dog) - dot_f32(&rocchio, &cat);
        assert!(
            rocchio_gap > raw_gap + 0.08,
            "expected Rocchio to widen dog-vs-cat separation (raw={raw_gap}, rocchio={rocchio_gap})"
        );

        // Degenerate case where bg cancels tag_mean falls back cleanly to normalized tag_mean
        let tiny_tag = [0.1f32, 0.0, 0.0, 0.0];
        let huge_bg = [1.0f32, 0.0, 0.0, 0.0];
        let fallback = rocchio_vector(&tiny_tag, Some(&huge_bg), 32).unwrap();
        assert!((fallback[0] - 1.0).abs() < 1e-5);
    }

    #[test]
    fn tag_ref_single_and_combined_late_score_fusion() {
        let root = std::env::temp_dir().join(format!("usyseek_tag_ref_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let root_str = root.to_string_lossy().into_owned();
        let ustr = |s: &str| UsyStr {
            ptr: s.as_ptr(),
            len: s.len(),
        };

        let mut buf = usy_buf_empty();
        let q = unsafe { usy_qd_open(ustr(&root_str), &mut buf) };
        unsafe { usy_buf_free(buf) };
        assert!(!q.is_null());

        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_ensure_collection(q, ustr("clip_model"), 5, &mut buf) },
            0
        );
        unsafe { usy_buf_free(buf) };

        // 5D toy CLIP embedding space:
        //   dim 0 = dog, dim 1 = jumping, dim 2 = cartoon,
        //   dim 3 = shared image-library cone/background,
        //   dim 4 = text-tower modality gap axis (orthogonal to image embeddings, producing
        //           realistic ~0.0-0.25 text-image cosines vs ~0.4-0.95 image-image cosines)
        let norm = |mut v: [f32; 5]| -> [f32; 5] {
            assert!(l2_normalize(&mut v));
            v
        };
        let rows: &[(u64, [f32; 5], &str)] = &[
            // 1, 2: tagged "dog" (sitting dogs)
            (1, norm([0.85, 0.00, 0.00, 0.50, 0.0]), r#"{"p":"C:/dog1.jpg","n":"dog1.jpg","t":["dog"]}"#),
            (2, norm([0.80, 0.05, 0.00, 0.55, 0.0]), r#"{"p":"C:/dog2.jpg","n":"dog2.jpg","t":["dog"]}"#),
            // 3: untagged sitting dog
            (3, norm([0.82, 0.00, 0.00, 0.52, 0.0]), r#"{"p":"C:/dog_sit.jpg","n":"dog_sit.jpg","t":[]}"#),
            // 4: untagged JUMPING DOG (matches both "jumping" and tag_ref:dog!)
            (4, norm([0.65, 0.65, 0.00, 0.40, 0.0]), r#"{"p":"C:/dog_jump.jpg","n":"dog_jump.jpg","t":[]}"#),
            // 5: untagged jumping person (matches "jumping", NOT dog)
            (5, norm([0.00, 0.85, 0.00, 0.50, 0.0]), r#"{"p":"C:/person_jump.jpg","n":"person_jump.jpg","t":[]}"#),
            // 6: cartoon jumping dog (tagged "cartoon" too -> penalized by -tag_ref:cartoon)
            (6, norm([0.60, 0.60, 0.85, 0.25, 0.0]), r#"{"p":"C:/cartoon_dog_jump.jpg","n":"cartoon_dog_jump.jpg","t":["cartoon"]}"#),
            // 7, 8, 9, 10: unrelated background photos (for Rocchio background mean)
            (7, norm([0.00, 0.00, 0.10, 0.99, 0.0]), r#"{"p":"C:/bg1.jpg","n":"bg1.jpg","t":[]}"#),
            (8, norm([0.05, 0.05, 0.00, 0.99, 0.0]), r#"{"p":"C:/bg2.jpg","n":"bg2.jpg","t":[]}"#),
            (9, norm([0.00, 0.10, 0.05, 0.99, 0.0]), r#"{"p":"C:/bg3.jpg","n":"bg3.jpg","t":[]}"#),
            (10, norm([0.00, 0.00, 0.90, 0.40, 0.0]), r#"{"p":"C:/cartoon1.jpg","n":"cartoon1.jpg","t":["cartoon"]}"#),
        ];

        let ids: Vec<u64> = rows.iter().map(|r| r.0).collect();
        let vecs: Vec<f32> = rows.iter().flat_map(|r| r.1).collect();
        let payloads = format!(
            "[{}]",
            rows.iter().map(|r| r.2).collect::<Vec<_>>().join(",")
        );
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe {
                usy_qd_upsert(
                    q,
                    ustr("clip_model"),
                    ids.as_ptr(),
                    ids.len(),
                    vecs.as_ptr(),
                    5,
                    ustr(&payloads),
                    &mut buf,
                )
            },
            0
        );
        unsafe { usy_buf_free(buf) };

        let query_json = |vec: Option<&[f32]>, req: &str| -> Result<Json, String> {
            let mut buf = usy_buf_empty();
            let (ptr, dim) = match vec {
                Some(v) => (v.as_ptr(), v.len()),
                None => (ptr::null(), 0),
            };
            let rc = unsafe {
                usy_qd_query(q, ustr("clip_model"), ptr, dim, ustr(req), &mut buf)
            };
            let bytes = unsafe { slice::from_raw_parts(buf.ptr, buf.len) }.to_vec();
            unsafe { usy_buf_free(buf) };
            if rc == 0 {
                Ok(serde_json::from_slice(&bytes).unwrap())
            } else {
                Err(String::from_utf8_lossy(&bytes).into_owned())
            }
        };

        // 1. Missing tag returns a helpful error
        let missing_err = query_json(None, r#"{"limit":10,"tag_refs":["unicorn"]}"#).unwrap_err();
        assert!(
            missing_err.contains("unicorn"),
            "unexpected error: {missing_err}"
        );

        // 2. Pure tag_ref:dog with -tag:dog finds untagged dogs first (id 3, then id 4)
        let res = query_json(
            None,
            r#"{"limit":10,"tag_refs":["dog"],"filter":{"tags_none":["dog"]},"fields":["n"]}"#,
        )
        .unwrap();
        let pts = res["points"].as_array().unwrap();
        assert_eq!(pts[0]["id"], 3);
        assert_eq!(pts[1]["id"], 4);

        // 3. Combined query: "jumping" text (simulated with realistic narrow CLIP text-cone
        //    scale: dim 1 = 0.28, dim 4 = 0.96 -> max text-image cosine ~0.24) + tag_ref:dog
        //    + -tag_ref:cartoon. Late z-score soft-AND fusion must rank real jumping dog (id 4)
        //    #1, beating sitting dogs (1,2,3), jumping person (5), and cartoon jumping dog (6).
        let text_jumping = norm([0.0, 0.28, 0.0, 0.0, 0.96]);
        let res = query_json(
            Some(&text_jumping),
            r#"{"limit":10,"tag_refs":["dog"],"not_tag_refs":["cartoon"],"fields":["n"]}"#,
        )
        .unwrap();
        let pts = res["points"].as_array().unwrap();
        assert_eq!(pts[0]["id"], 4, "expected real jumping dog #1, got {pts:?}");
        let pos_real_jump = pts.iter().position(|p| p["id"] == 4).unwrap();
        let pos_cartoon_jump = pts.iter().position(|p| p["id"] == 6).unwrap();
        assert!(
            pos_real_jump < pos_cartoon_jump,
            "expected real jumping dog before cartoon jumping dog"
        );

        // 4. Deterministic pagination on multi-signal query
        let page1 = query_json(
            Some(&text_jumping),
            r#"{"limit":3,"offset":0,"tag_refs":["dog"],"fields":["n"]}"#,
        )
        .unwrap();
        let page2 = query_json(
            Some(&text_jumping),
            r#"{"limit":3,"offset":3,"tag_refs":["dog"],"fields":["n"]}"#,
        )
        .unwrap();
        let full = query_json(
            Some(&text_jumping),
            r#"{"limit":6,"offset":0,"tag_refs":["dog"],"fields":["n"]}"#,
        )
        .unwrap();
        let mut combined = page1["points"].as_array().unwrap().clone();
        combined.extend(page2["points"].as_array().unwrap().iter().cloned());
        assert_eq!(combined, *full["points"].as_array().unwrap());

        unsafe { usy_qd_free(q) };
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn dedup_grouping_and_pagination() {
        let root = std::env::temp_dir().join(format!(
            "usyseek_dedup_test_{}_{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = fs::remove_dir_all(&root);
        fs::create_dir_all(&root).unwrap();

        let ustr = |s: &str| UsyStr {
            ptr: s.as_ptr(),
            len: s.len(),
        };
        let root_str = root.to_string_lossy().into_owned();
        let mut buf = usy_buf_empty();
        let q = unsafe { usy_qd_open(ustr(&root_str), &mut buf) };
        unsafe { usy_buf_free(buf) };
        assert!(!q.is_null());

        let coll = "dedup_test";
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe { usy_qd_ensure_collection(q, ustr(coll), 4, &mut buf) },
            0
        );
        unsafe { usy_buf_free(buf) };

        let norm = |v: [f32; 4]| -> [f32; 4] {
            let n = v.iter().map(|x| x * x).sum::<f32>().sqrt();
            [v[0] / n, v[1] / n, v[2] / n, v[3] / n]
        };

        // 3 groups:
        // Group A (ids 1, 2, 3): near-identical copies of [1, 0, 0, 0]
        // Group B (ids 4, 5): near-identical copies of [0.8, 0.6, 0, 0]
        // Group C (id 6): distinct [0.5, 0, 0.866, 0]
        let ids: [u64; 6] = [1, 2, 3, 4, 5, 6];
        let vecs: [[f32; 4]; 6] = [
            norm([1.0, 0.0, 0.0, 0.0]),
            norm([0.99, 0.14, 0.0, 0.0]),   // cos ~0.990 with id 1 (clearly < 1.0 in f16, >= 0.98)
            norm([0.985, 0.0, 0.17, 0.0]),  // cos ~0.985 with id 1 (>= 0.98)
            norm([0.8, 0.6, 0.0, 0.0]),     // cos 0.8 with id 1
            norm([0.78, 0.625, 0.05, 0.0]), // cos ~0.998 with id 4, lower score on qvec than id 4
            norm([0.5, 0.0, 0.866, 0.0]),   // cos 0.5 with id 1
        ];
        let flat: Vec<f32> = vecs.iter().flat_map(|v| v.iter().copied()).collect();
        let payloads = r#"[
            {"n":"a1.jpg","t":["cat"]},
            {"n":"a2.jpg","t":["cat"]},
            {"n":"a3.jpg","t":["cat"]},
            {"n":"b1.jpg","t":["cat"]},
            {"n":"b2.jpg","t":["cat"]},
            {"n":"c1.jpg","t":["cat"]}
        ]"#;
        let mut buf = usy_buf_empty();
        assert_eq!(
            unsafe {
                usy_qd_upsert(
                    q,
                    ustr(coll),
                    ids.as_ptr(),
                    ids.len(),
                    flat.as_ptr(),
                    4,
                    ustr(payloads),
                    &mut buf,
                )
            },
            0
        );
        unsafe { usy_buf_free(buf) };

        let query_json = |vec: &[f32], req: &str| -> Json {
            let mut b = usy_buf_empty();
            let rc = unsafe {
                usy_qd_query(q, ustr(coll), vec.as_ptr(), vec.len(), ustr(req), &mut b)
            };
            let s = if b.ptr.is_null() {
                String::new()
            } else {
                String::from_utf8_lossy(unsafe { slice::from_raw_parts(b.ptr, b.len) }).into_owned()
            };
            unsafe { usy_buf_free(b) };
            assert_eq!(rc, 0, "query failed: {s}");
            serde_json::from_str(&s).unwrap()
        };

        let qvec = norm([1.0, 0.0, 0.0, 0.0]);

        // 1. Threshold 1.0 disables dedup completely -> all 6 items returned flat, no "d" field
        let disabled = query_json(
            &qvec,
            r#"{"limit":10,"dedup_threshold":1.0,"fields":["n"]}"#,
        );
        let pts = disabled["points"].as_array().unwrap();
        assert_eq!(pts.len(), 6);
        assert!(pts.iter().all(|p| p.get("d").is_none()));

        // 2. Threshold 0.98 collapses into 3 groups: A (1 + 2 dups), B (4 + 1 dup), C (6 + 0 dups)
        let grouped = query_json(
            &qvec,
            r#"{"limit":10,"dedup_threshold":0.98,"fields":["n"]}"#,
        );
        let pts = grouped["points"].as_array().unwrap();
        assert_eq!(pts.len(), 3, "expected 3 groups, got {pts:?}");
        assert_eq!(pts[0]["id"], 1);
        assert_eq!(pts[0]["d"].as_array().unwrap().len(), 2);
        assert_eq!(pts[1]["id"], 4);
        assert_eq!(pts[1]["d"].as_array().unwrap().len(), 1);
        assert_eq!(pts[2]["id"], 6);
        assert!(pts[2].get("d").is_none());
        assert_eq!(grouped["more"], false);
        assert_eq!(grouped["next"], 6);

        // 3. Paginated dedup with limit=2: page 1 gets groups A & B (consuming all 5 raw points)
        //    and page 2 gets group C starting at offset=5.
        let p1 = query_json(
            &qvec,
            r#"{"limit":2,"offset":0,"dedup_threshold":0.98,"fields":["n"]}"#,
        );
        let p1_pts = p1["points"].as_array().unwrap();
        assert_eq!(p1_pts.len(), 2);
        assert_eq!(p1_pts[0]["d"].as_array().unwrap().len(), 2);
        assert_eq!(p1_pts[1]["d"].as_array().unwrap().len(), 1);
        assert_eq!(p1["more"], true);
        assert_eq!(p1["next"], 5);

        let p2 = query_json(
            &qvec,
            r#"{"limit":2,"offset":5,"dedup_threshold":0.98,"fields":["n"]}"#,
        );
        let p2_pts = p2["points"].as_array().unwrap();
        assert_eq!(p2_pts.len(), 1);
        assert_eq!(p2_pts[0]["id"], 6);
        assert_eq!(p2["more"], false);
        assert_eq!(p2["next"], 6);

        unsafe { usy_qd_free(q) };
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn tokenizer_fixed_and_dynamic_modes() {
        let tok_path =
            std::env::temp_dir().join(format!("usyseek_tok_test_{}.json", std::process::id()));
        // Minimal WordLevel tokenizer with BOS=1, EOS=2 TemplateProcessing (same pattern as Mistral)
        let tok_json = r#"{
            "version": "1.0",
            "truncation": null,
            "padding": null,
            "added_tokens": [
                {"id": 0, "content": "<pad>", "single_word": false, "lstrip": false, "rstrip": false, "normalized": false, "special": true},
                {"id": 1, "content": "<s>", "single_word": false, "lstrip": false, "rstrip": false, "normalized": false, "special": true},
                {"id": 2, "content": "</s>", "single_word": false, "lstrip": false, "rstrip": false, "normalized": false, "special": true},
                {"id": 3, "content": "<unk>", "single_word": false, "lstrip": false, "rstrip": false, "normalized": false, "special": true}
            ],
            "normalizer": null,
            "pre_tokenizer": {"type": "Whitespace"},
            "post_processor": {
                "type": "TemplateProcessing",
                "single": [
                    {"SpecialToken": {"id": "<s>", "type_id": 0}},
                    {"Sequence": {"id": "A", "type_id": 0}},
                    {"SpecialToken": {"id": "</s>", "type_id": 0}}
                ],
                "pair": [
                    {"SpecialToken": {"id": "<s>", "type_id": 0}},
                    {"Sequence": {"id": "A", "type_id": 0}},
                    {"SpecialToken": {"id": "</s>", "type_id": 0}},
                    {"Sequence": {"id": "B", "type_id": 1}},
                    {"SpecialToken": {"id": "</s>", "type_id": 1}}
                ],
                "special_tokens": {
                    "<s>": {"id": "<s>", "ids": [1], "tokens": ["<s>"]},
                    "</s>": {"id": "</s>", "ids": [2], "tokens": ["</s>"]}
                }
            },
            "decoder": null,
            "model": {
                "type": "WordLevel",
                "vocab": {"<pad>": 0, "<s>": 1, "</s>": 2, "<unk>": 3, "red": 4, "cat": 5, "blue": 6, "dog": 7, "hat": 8},
                "unk_token": "<unk>"
            }
        }"#;
        fs::write(&tok_path, tok_json).unwrap();
        let path_str = tok_path.to_string_lossy().into_owned();
        let ustr = |s: &str| UsyStr {
            ptr: s.as_ptr(),
            len: s.len(),
        };

        // Fixed padding mode
        let mut buf = usy_buf_empty();
        let fixed = unsafe { usy_tok_load(ustr(&path_str), 6, &mut buf) };
        let err_msg = if buf.ptr.is_null() {
            String::new()
        } else {
            String::from_utf8_lossy(unsafe { slice::from_raw_parts(buf.ptr, buf.len) }).into_owned()
        };
        unsafe { usy_buf_free(buf) };
        assert!(!fixed.is_null(), "usy_tok_load failed: {err_msg}");
        let mut ids = [-1i64; 6];
        let n = unsafe { usy_tok_encode(fixed, ustr("red cat"), ids.as_mut_ptr()) };
        assert_eq!(n, 6);
        assert_eq!(ids, [1, 4, 5, 2, 0, 0]);
        unsafe { usy_tok_free(fixed) };

        // Dynamic unpadded mode
        let mut buf = usy_buf_empty();
        let dyn_tok = unsafe { usy_tok_load_ex(ustr(&path_str), 5, false, &mut buf) };
        unsafe { usy_buf_free(buf) };
        assert!(!dyn_tok.is_null());
        let mut dyn_ids = [-1i64; 5];
        let n_short = unsafe { usy_tok_encode(dyn_tok, ustr("red cat"), dyn_ids.as_mut_ptr()) };
        assert_eq!(n_short, 4);
        assert_eq!(&dyn_ids[..n_short], &[1, 4, 5, 2]);

        // Dynamic truncation preserves BOS and EOS within max_length=5
        let n_long = unsafe {
            usy_tok_encode(
                dyn_tok,
                ustr("red cat blue dog hat"),
                dyn_ids.as_mut_ptr(),
            )
        };
        assert_eq!(n_long, 5);
        assert_eq!(dyn_ids, [1, 4, 5, 6, 2]);
        unsafe { usy_tok_free(dyn_tok) };

        let _ = fs::remove_file(&tok_path);
    }
}
