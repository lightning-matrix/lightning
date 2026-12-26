use super::*;
use matrix_sdk::ruma::{api::client::sync::sync_events::msc4186 as v5, room_id, serde::Raw, user_id};
use matrix_sdk::test_utils::mocks::MatrixMockServer;
use matrix_sdk_base::RequestedRequiredStates;

const DM: &str = "!dm:localhost";
const BOB: &str = "@bob:localhost";

async fn sync_dm(client: &Client, room_name: Option<&str>) {
    let own = client.user_id().unwrap().to_string();
    let mut state = vec![
        json!({"type": "m.room.create", "state_key": "", "sender": own, "event_id": "$create",
            "origin_server_ts": 1, "content": {"room_version": "11"}}),
        json!({"type": "m.room.member", "state_key": own, "sender": own, "event_id": "$own",
            "origin_server_ts": 2, "content": {"membership": "join"}}),
        json!({"type": "m.room.member", "state_key": BOB, "sender": BOB, "event_id": "$bob",
            "origin_server_ts": 3, "content": {"membership": "join", "displayname": "Bob"}}),
    ];
    if let Some(name) = room_name {
        state.push(json!({"type": "m.room.name", "state_key": "", "sender": own,
            "event_id": "$name", "origin_server_ts": 4, "content": {"name": name}}));
    }
    let mut entry = v5::response::Room::default();
    entry.required_state = state
        .into_iter()
        .map(|event| Raw::from_json_string(event.to_string()).unwrap())
        .collect();
    let mut rooms = v5::Response::new("rooms".to_owned());
    rooms.rooms.insert(room_id!("!dm:localhost").to_owned(), entry);
    client
        .process_sliding_sync_test_helper(&rooms, &RequestedRequiredStates::default())
        .await
        .unwrap();
    let mut direct = v5::Response::new("direct".to_owned());
    direct.extensions.account_data.global = vec![Raw::from_json_string(
        json!({"type": "m.direct", "content": {BOB: [DM]}}).to_string(),
    )
    .unwrap()];
    client
        .process_sliding_sync_test_helper(&direct, &RequestedRequiredStates::default())
        .await
        .unwrap();
}

#[tokio::test]
async fn a_dm_titled_by_its_peer_names_the_peer() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    sync_dm(&client, None).await;
    let room = client.get_room(room_id!("!dm:localhost")).unwrap();
    assert_eq!(
        room_name_parts(&room).await,
        ("Bob".to_owned(), true, Some(user_id!("@bob:localhost").to_owned()))
    );
}

#[tokio::test]
async fn a_named_dm_keeps_its_own_title_even_when_it_matches_the_peer() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    sync_dm(&client, Some("Bob")).await;
    let room = client.get_room(room_id!("!dm:localhost")).unwrap();
    assert_eq!(room_name_parts(&room).await, ("Bob".to_owned(), true, None));
}

#[test]
fn a_generated_title_is_the_peers_only_with_one_hero_of_that_name() {
    let hero = |id: &str, name: Option<&str>| matrix_sdk::RoomHero {
        user_id: OwnedUserId::try_from(id).unwrap(),
        display_name: name.map(str::to_owned),
        avatar_url: None,
    };
    let bob = user_id!("@bob:localhost");
    assert!(title_is_sole_hero(bob, &[hero(BOB, Some("Bob"))], "Bob"));
    assert!(!title_is_sole_hero(bob, &[hero(BOB, None)], "Empty Room"));
    assert!(!title_is_sole_hero(bob, &[hero("@eve:localhost", Some("Bob"))], "Bob"));
    assert!(!title_is_sole_hero(
        bob,
        &[hero(BOB, Some("Bob")), hero("@eve:localhost", Some("Eve"))],
        "Bob and Eve"
    ));
}
