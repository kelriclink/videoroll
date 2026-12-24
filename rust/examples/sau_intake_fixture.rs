// Test-only original native intake router. Deliberately never starts the
// checker, browser runtime or publishing worker. Private PG Unix only.
use anyhow::{bail, ensure, Result};
use std::{env, fs, net::SocketAddr, os::unix::fs::{FileTypeExt, MetadataExt}, path::Path, sync::Arc};
const SECRET: &str = "synthetic-sau-intake-fixture-hmac-only";
fn hex(s:&str,n:usize)->bool{s.len()==n&&s.bytes().all(|v|v.is_ascii_digit()||matches!(v,b'a'..=b'f'))}
fn verify(root:&str,url:&str,marker:&str)->Result<()> {
    let tail=root.strip_prefix("/tmp/vr-sau-intake-").ok_or_else(||anyhow::anyhow!("not a fixture root"))?;
    ensure!((8..=32).contains(&tail.len()) && tail.bytes().all(|v|v.is_ascii_lowercase()||v.is_ascii_digit()||v==b'_'));
    let meta=fs::symlink_metadata(root)?;
    ensure!(meta.is_dir()&&meta.mode()&0o077==0&&meta.uid()==fs::metadata("/proc/self")?.uid());
    let pg=Path::new(root).join("pg");ensure!(fs::symlink_metadata(&pg)?.is_dir());
    ensure!(fs::symlink_metadata(pg.join(".s.PGSQL.5432"))?.file_type().is_socket());
    let p=url.strip_prefix("postgresql://postgres:").ok_or_else(||anyhow::anyhow!("fixture DSN required"))?;
    let (password,host)=p.split_once("@localhost/postgres?host=").ok_or_else(||anyhow::anyhow!("fixture socket required"))?;
    ensure!(hex(password,32) && host==format!("{root}/pg").replace('/',"%2F") && hex(marker,32));
    ensure!(env::vars_os().all(|(k,_)| !k.to_string_lossy().starts_with("PG")));
    ensure!(env::var("STORAGE_ROOT").ok().is_none_or(|v|v==root));
    let net=fs::read_to_string("/proc/net/dev")?;
    let mut interfaces=net.lines().skip(2).filter_map(|l|l.split_once(':').map(|(n,_)|n.trim()));
    ensure!(interfaces.next()==Some("lo") && interfaces.next().is_none());
    let login=match env::var("VR_SAU_INTAKE_FIXTURE_LOGIN_START").ok().as_deref(){
        None=> "false", Some("true")=> "true", _=>bail!("unexpected fixture login admission flag"),
    };
    for (k,v) in [
        ("VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK","true"),("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH","true"),
        ("VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN",login),("VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX","false"),
        ("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY","true"),("VIDEOROLL_V2_STORAGE_ROOT",root)] {
        ensure!(env::var(k).ok().as_deref()==Some(v),"unexpected fixture flags");
    }
    Ok(())
}
#[tokio::main]
async fn main()->Result<()> {
    let root=env::var("VR_SAU_INTAKE_FIXTURE_ROOT")?;
    let url=env::var("VR_SAU_INTAKE_FIXTURE_DATABASE_URL")?;
    let marker=env::var("VR_SAU_INTAKE_FIXTURE_MARKER")?;
    verify(&root,&url,&marker)?;
    let bind:SocketAddr=env::var("VR_SAU_INTAKE_FIXTURE_BIND")?.parse()?;
    if !bind.ip().is_loopback() || bind.port()==18087 || bind.port()==18080 {bail!("fixture bind only");}
    let pool=sqlx::PgPool::connect(&url).await?;
    let ok:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM sau_direct_intake_fixture_marker WHERE marker=$1)")
        .bind(marker).fetch_one(&pool).await?;
    ensure!(ok,"fixture marker missing");
    let state=Arc::new(videoroll_v2::sau_account_native_v1::SauState::new(pool,SECRET)?);
    let listener=tokio::net::TcpListener::bind(bind).await?;
    axum::serve(listener,videoroll_v2::sau_account_native_v1::router(state)).await?;
    Ok(())
}
