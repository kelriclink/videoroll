//! Saved automatic publication policy, shared with the manual publishing API.
use crate::{AppResult, Database, domain::WorkItem};
use serde_json::{Value, json};

#[derive(Debug, Clone)]
pub struct PublishSelection {
    pub enabled: bool,
    pub platforms: Vec<String>,
}

fn selection(saved: &Value, overrides: &Value) -> AppResult<PublishSelection> {
    let (enabled, platforms) = crate::task_manual::auto_platform_selection(saved, overrides)?;
    Ok(PublishSelection { enabled, platforms })
}

pub async fn read_selection(db: &Database, job: &WorkItem) -> AppResult<PublishSelection> {
    let saved = crate::settings::effective(db, "subtitle.auto_profile").await?;
    let overrides: Option<Value> =
        sqlx::query_scalar("SELECT configuration FROM vr2_workflows WHERE id=$1")
            .bind(job.workflow_id)
            .fetch_optional(&db.pool)
            .await?;
    selection(&saved, &overrides.unwrap_or(json!({})))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn no_targets_means_no_auto_publish() {
        let p = selection(
            &json!({"auto_publish":true,"auto_publish_platforms":[]}),
            &json!({}),
        ).unwrap();
        assert!(p.enabled);
        assert!(p.platforms.is_empty());
    }

    #[test]
    fn overrides_are_validated_and_deduplicated() {
        let saved = json!({"auto_publish":false,"auto_publish_platforms":[]});
        let p = selection(
            &saved,
            &json!({"auto_publish":true,"auto_publish_platforms":["bilibili","bilibili"]}),
        ).unwrap();
        assert!(p.enabled);
        assert_eq!(p.platforms, vec!["bilibili"]);
        assert!(selection(&saved, &json!({"auto_publish_platforms":["unknown"]})).is_err());
    }
}
