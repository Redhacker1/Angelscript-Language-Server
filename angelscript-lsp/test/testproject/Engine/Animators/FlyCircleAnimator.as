shared class AnimatorFlyCircle : Animator, ISerializable
{

	AnimatorFlyCircle(uint time, const vector3df &in center, float radius, float speed, const vector3df &in direction)
	{

		Center = center;
		Direction = direction;
		Radius = radius;
		Speed = speed;
		StartTime = time;
		init();
	}

	void animate(ISceneNode@ handle, uint dtMs) override
	{
		if (@handle == null )
		    return;

		const float t = (dtMs-StartTime) * Speed;

		handle.setPosition((Center) + Radius * (VecU*cos(t) + VecV*sin(t)));
	}

	void init()
	{
		Direction.normalize();

		if (Direction.Y != 0)
			VecV = vector3df(50,0,0).crossProduct(Direction).normalize();
		else
			VecV = vector3df(0,50,0).crossProduct(Direction).normalize();
		VecU = VecV.crossProduct(Direction).normalize();
	}
	
	
	void serialize(FlaceSerializer@ serializer) 
	{
		serializer.Write3DVectF(Center);
		serializer.Write3DVectF(Direction);
		serializer.WriteF32(Radius);
		serializer.WriteF32(Speed);
	}
	
	void deserialize(FlaceDeserializer@ deserializer)
	{
		const vector3df oldDir = Direction;

		Center = deserializer.Read3DVectF();
		Direction = deserializer.Read3DVectF();
		Radius = deserializer.ReadF32();
		Speed = deserializer.ReadF32();

		print(Center.toString());
		print(Direction.toString());
		print(toString(Radius));
		print(toString(Speed));

		if (!(oldDir == Direction))
			init();
	}
	

    // circle center
    vector3df Center;
    // up-vector, normal to the circle's plane
    vector3df Direction;
    // Two helper vectors
    vector3df VecU;
    vector3df VecV;
    float Radius;
    float Speed;
    uint StartTime;

}