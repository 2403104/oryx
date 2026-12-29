// Flow control (publisher side): tracks subscriber positions from STATUS messages,
// limits how far the publisher can write, and applies the slow-subscriber policy (kick or block).
